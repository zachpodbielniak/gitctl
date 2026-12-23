/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-config.c - Configuration loader and accessor implementation */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-redact-private.h"
#include "core/gitctl-remote-url-private.h"

#include <gio/gio.h>
#include <string.h>
#include <yaml-glib.h>

/* ── Private structure ────────────────────────────────────────────── */

/*
 * HostEntry:
 * @forge: the forge whose `hosts` list this is from
 * @name: the hostname as written
 * @api_url: (nullable): its own API origin
 * @token: (nullable): its own token, "" for a key without a value
 * @token_file: (nullable): path of its own token, "" likewise
 * @builtin: %TRUE for the hosts gitctl knows without a config
 *
 * One host of one forge.  The record is a unit: nothing in it is ever
 * combined with another record, not even of the same hostname.
 */
typedef struct {
	GctlForgeType  forge;
	gchar         *name;
	gchar         *api_url;
	gchar         *token;
	gchar         *token_file;
	gboolean       builtin;
} HostEntry;

struct _GctlConfig
{
	GObject parent_instance;

	gchar            *config_path;
	GctlOutputFormat  default_output_format;
	gchar            *default_remote;
	gchar            *default_branch;
	GctlForgeType     default_forge;
	GPtrArray        *host_entries;  /* HostEntry*, in the order listed */
	GHashTable       *default_hosts; /* gchar* forge key -> gchar* default hostname */
	GHashTable       *ssh_hosts;    /* gchar* forge key -> gchar* SSH hostname */
	GHashTable       *aliases;       /* gchar* alias -> gchar* expanded */
	GHashTable       *tokens;        /* gchar* forge key -> gchar* token */
	GHashTable       *token_files;   /* gchar* forge key -> gchar* path */
	GHashTable       *api_urls;      /* gchar* forge key -> gchar* API origin */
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

/* Frees a HostEntry; the GDestroyNotify of host_entries. */
static void
host_entry_free(gpointer data)
{
	HostEntry *entry;

	entry = (HostEntry *)data;
	g_free(entry->name);
	g_free(entry->api_url);
	g_free(entry->token);
	g_free(entry->token_file);
	g_free(entry);
}

/*
 * find_host_entry:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname
 *
 * Finds the `hosts` entry of @forge_type for @host.  Hostnames compare
 * without regard to case, so that a different spelling does not hide
 * an entry's own token.  Another forge's entry for @host is not looked
 * at.
 *
 * Returns: (transfer none) (nullable): the entry, or %NULL
 */
static HostEntry *
find_host_entry(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	guint i;

	if (text_is_blank(host))
		return NULL;

	for (i = 0; i < self->host_entries->len; i++) {
		HostEntry *entry;

		entry = (HostEntry *)g_ptr_array_index(self->host_entries, i);
		if (entry->forge == forge_type &&
		    g_ascii_strcasecmp(entry->name, host) == 0)
			return entry;
	}

	return NULL;
}

/*
 * find_last_host_entry:
 * @self: a #GctlConfig
 * @host: a hostname
 *
 * Returns: (transfer none) (nullable): the entry for @host listed last,
 *     whatever its forge, or %NULL
 */
static HostEntry *
find_last_host_entry(
	GctlConfig  *self,
	const gchar *host
){
	guint i;

	for (i = self->host_entries->len; i > 0; i--) {
		HostEntry *entry;

		entry = (HostEntry *)g_ptr_array_index(
			self->host_entries, i - 1);
		if (g_ascii_strcasecmp(entry->name, host) == 0)
			return entry;
	}

	return NULL;
}

/*
 * add_host_entry:
 * @self: a #GctlConfig
 * @entry: (transfer full): the entry to add
 *
 * Appends @entry.  An earlier entry for the same forge and host is
 * removed as a whole: a field that only the earlier one had must not
 * survive, or its token would go to the later one's api_url.  An entry
 * for the same host under another forge stays; the one listed last says
 * which forge the host is when --forge does not.
 */
static void
add_host_entry(
	GctlConfig *self,
	HostEntry  *entry
){
	g_autofree gchar *shown = NULL;
	HostEntry *other;

	shown = gctl_arg_for_message(entry->name);
	other = find_host_entry(self, entry->forge, entry->name);
	if (other != NULL) {
		g_warning("gitctl: forges.%s.hosts lists '%s' more than once; "
		          "only the last entry is used, and nothing of the "
		          "earlier one", forge_type_key(entry->forge),
		          shown);
		g_ptr_array_remove(self->host_entries, other);
	}

	other = find_last_host_entry(self, entry->name);
	if (other != NULL && !other->builtin)
		g_warning("gitctl: host '%s' is listed under forges.%s and "
		          "forges.%s; without --forge it is a %s host",
		          shown, forge_type_key(other->forge),
		          forge_type_key(entry->forge),
		          forge_type_key(entry->forge));

	g_ptr_array_add(self->host_entries, entry);
}

/* Adds one of the hosts gitctl knows without a config. */
static void
add_builtin_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *name
){
	HostEntry *entry;

	entry = g_new0(HostEntry, 1);
	entry->forge = forge_type;
	entry->name = g_strdup(name);
	entry->builtin = TRUE;
	add_host_entry(self, entry);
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
	g_autofree gchar *shown = NULL;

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

	shown = gctl_arg_for_message(str);
	g_warning("gitctl: unknown output format '%s', using 'table'", shown);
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
	add_builtin_host(self, GCTL_FORGE_TYPE_GITHUB, "github.com");
	add_builtin_host(self, GCTL_FORGE_TYPE_GITLAB, "gitlab.com");
	add_builtin_host(self, GCTL_FORGE_TYPE_FORGEJO, "codeberg.org");

	/* Default host per forge — matches the hosts above */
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
		else {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(val);
			g_warning("gitctl: unknown forge type '%s' in "
			          "default_forge, keeping default", shown);
		}
	}
}

/*
 * drop_hosts_for_forge:
 * @self: a #GctlConfig
 * @ft: the forge whose hosts to drop
 *
 * Removes every host entry of @ft.  A "hosts" list in the config
 * replaces the built-in hosts for that forge (so codeberg.org does not
 * keep a private Forgejo api_url).  Other forges are left as they are.
 */
static void
drop_hosts_for_forge(
	GctlConfig    *self,
	GctlForgeType  ft
){
	guint i;

	for (i = self->host_entries->len; i > 0; i--) {
		HostEntry *entry;

		entry = (HostEntry *)g_ptr_array_index(
			self->host_entries, i - 1);
		if (entry->forge == ft)
			g_ptr_array_remove_index(self->host_entries, i - 1);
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
 *     forge, then adds one HostEntry per host.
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
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(forge_name);
			g_warning("gitctl: unknown forge '%s' in config, "
			          "skipping", shown);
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
				HostEntry *entry;

				entry = g_new0(HostEntry, 1);
				entry->forge = ft;
				entry->name = g_strdup(trimmed);
				if (!text_is_blank(host_api_url))
					entry->api_url = g_strdup(host_api_url);
				entry->token = g_strdup(host_token);
				entry->token_file = g_strdup(host_token_file);
				add_host_entry(self, entry);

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
	g_clear_pointer(&self->host_entries, g_ptr_array_unref);
	g_clear_pointer(&self->default_hosts, g_hash_table_unref);
	g_clear_pointer(&self->ssh_hosts, g_hash_table_unref);
	g_clear_pointer(&self->aliases, g_hash_table_unref);
	g_clear_pointer(&self->tokens, g_hash_table_unref);
	g_clear_pointer(&self->token_files, g_hash_table_unref);
	g_clear_pointer(&self->api_urls, g_hash_table_unref);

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

	self->host_entries  = g_ptr_array_new_with_free_func(host_entry_free);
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

	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(path);
		g_debug("gitctl: loaded configuration from %s", shown);
	}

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
	HostEntry *entry;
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

	/*
	 * A host listed under a forge's `hosts` (or built in) wins; of two
	 * forges, the one listed last.
	 */
	entry = find_last_host_entry(self, hostname);
	if (entry != NULL)
		return entry->forge;

	/*
	 * Otherwise a forge's explicit `ssh_host` names it too: the
	 * ssh alias of a forge whose HTTPS name is different.  Only
	 * the explicit table is read here, not the default_host
	 * fallback of gctl_config_get_ssh_host().
	 */
	for (i = 0; i < G_N_ELEMENTS(forge_types); i++) {
		ft = forge_types[i];
		if (gctl_same_host(hostname, (const gchar *)g_hash_table_lookup(
		        self->ssh_hosts, forge_type_key(ft))))
			return ft;
	}

	return GCTL_FORGE_TYPE_UNKNOWN;
}

gboolean
gctl_config_has_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	return find_host_entry(self, forge_type, host) != NULL;
}

gboolean
gctl_config_host_has_api_url(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const HostEntry *entry;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	entry = find_host_entry(self, forge_type, host);
	return entry != NULL && entry->api_url != NULL;
}

gboolean
gctl_config_api_url_is_of_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *key;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	/* the getters of both hosts would put GITCTL_HOST_* first */
	key = forge_type_key(forge_type);
	return gctl_same_host(host, (const gchar *)g_hash_table_lookup(
	           self->default_hosts, key)) ||
	       gctl_same_host(host, (const gchar *)g_hash_table_lookup(
	           self->ssh_hosts, key));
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
	HostEntry   *entry;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	entry = find_host_entry(self, forge_type, host);
	if (entry != NULL && entry->api_url != NULL)
		return entry->api_url;

	forge_api_url = gctl_config_get_api_url(self, forge_type);
	if (forge_api_url == NULL)
		return NULL;

	if (host == NULL || host[0] == '\0')
		return forge_api_url;

	if (entry != NULL ||
	    gctl_config_get_forge_for_host(self, host) == forge_type)
		return forge_api_url;

	if (gctl_same_host(host,
	        gctl_config_get_default_host(self, forge_type)) ||
	    gctl_same_host(host, gctl_config_get_ssh_host(self, forge_type)))
		return forge_api_url;

	return NULL;
}

/*
 * read_token_file:
 * @path: path that may start with ~
 * @error: (nullable): return location for a #GError
 *
 * The error never carries any of the file's contents, and @path only as
 * gctl_arg_for_message() has it.  The contents are not checked: that is
 * gctl_api_clean_token()'s part.
 *
 * Returns: (transfer full) (nullable): the file's contents, or %NULL
 *     with @error set if the file cannot be read
 */
static gchar *
read_token_file(
	const gchar  *path,
	GError      **error
){
	g_autoptr(GError) problem = NULL;
	g_autofree gchar *expanded = NULL;
	g_autofree gchar *contents = NULL;
	gsize len;
	gsize i;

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

	if (!g_file_get_contents(expanded, &contents, &len, &problem)) {
		g_autofree gchar *said = NULL;

		/* GLib repeats the path, which may be a URL by mistake */
		said = gctl_text_hide_arg(problem->message, expanded);
		g_set_error_literal(error, problem->domain, problem->code,
			said);
		return NULL;
	}

	/* a NUL must not hide what follows it: make it one that is refused */
	for (i = 0; i < len; i++) {
		if (contents[i] == '\0')
			contents[i] = '\001';
	}

	return (gchar *)g_steal_pointer(&contents);
}

/**
 * gctl_config_get_token:
 * @self: a #GctlConfig
 * @forge_type: forge to look up
 * @error: (nullable): return location for a #GError
 *
 * Returns a token from the config file or from token_file.  Environment
 * variables are resolved by #GctlHttpClient, not here.
 *
 * %NULL without @error means that there is none: no key, an empty one,
 * or a token_file that cannot be read.  %NULL with @error
 * (%GCTL_ERROR_AUTH) means that there is one which is not a token; no
 * other credential may be sent in its place.
 *
 * Returns: (transfer none) (nullable): the token
 */
const gchar *
gctl_config_get_token(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	GError        **error
){
	g_autoptr(GError) clean_error = NULL;
	g_autofree gchar *raw = NULL;
	g_autofree gchar *clean = NULL;
	const gchar *path;
	const gchar *key;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	key = forge_type_key(forge_type);
	path = NULL;
	raw = g_strdup((const gchar *)g_hash_table_lookup(self->tokens, key));
	if (text_is_blank(raw)) {
		path = (const gchar *)g_hash_table_lookup(
			self->token_files, key);
		if (path == NULL)
			return NULL;
		g_free(raw);
		raw = read_token_file(path, NULL);
	}

	clean = gctl_api_clean_token(raw, &clean_error);
	if (clean_error != NULL) {
		if (path != NULL) {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(path);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
				"cannot use the token_file '%s' of forges.%s: %s",
				shown, key, clean_error->message);
		} else
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
				"cannot use the token of forges.%s: %s",
				key, clean_error->message);
		return NULL;
	}
	if (clean == NULL)
		return NULL;

	/* a file is read once per process */
	g_hash_table_insert(self->tokens, g_strdup(key),
	                    g_steal_pointer(&clean));
	return (const gchar *)g_hash_table_lookup(self->tokens, key);
}

/*
 * url_base:
 * @url: (nullable): an absolute URL
 *
 * Normalises @url to "scheme://host:port/path" for comparison: scheme
 * and host lower-cased, the port explicit, no slash at the end, and no
 * query.  The path counts, because one gateway can serve several forges
 * below different paths.
 *
 * Returns: (transfer full) (nullable): the address, or %NULL
 */
static gchar *
url_base(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *scheme = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *path = NULL;
	gsize len;
	gint port;

	if (text_is_blank(url))
		return NULL;

	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_PATH, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;

	scheme = g_ascii_strdown(g_uri_get_scheme(uri), -1);
	host = g_ascii_strdown(g_uri_get_host(uri), -1);
	port = g_uri_get_port(uri);
	if (port < 0)
		port = (g_strcmp0(scheme, "http") == 0) ? 80 : 443;

	path = g_strdup(g_uri_get_path(uri));
	len = strlen(path);
	while (len > 0 && path[len - 1] == '/')
		path[--len] = '\0';

	return g_strdup_printf("%s://%s:%d%s", scheme, host, port, path);
}

/*
 * base_covers:
 * @base: (nullable): an API address from url_base()
 * @want: a request address from url_base()
 *
 * Returns: %TRUE if @want is @base or below it
 */
static gboolean
base_covers(
	const gchar *base,
	const gchar *want
){
	gsize len;

	if (base == NULL || !g_str_has_prefix(want, base))
		return FALSE;

	len = strlen(base);
	return want[len] == '\0' || want[len] == '/';
}

/*
 * derived_base:
 * @forge_type: forge of @host
 * @host: a hostname
 *
 * Returns: (transfer full) (nullable): the API address that follows
 *     from the name @host alone
 */
static gchar *
derived_base(
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_autofree gchar *url = NULL;

	url = gctl_api_default_base(forge_type, host);
	return url_base(url);
}

/*
 * entry_base:
 * @entry: a host entry
 *
 * Returns: (transfer full) (nullable): the entry's own API address: its
 *     `api_url`, else the one that follows from its name
 */
static gchar *
entry_base(const HostEntry *entry)
{
	return entry->api_url != NULL
		? url_base(entry->api_url)
		: derived_base(entry->forge, entry->name);
}

/*
 * entry_has_token:
 * @entry: (nullable): a host entry
 *
 * Returns: %TRUE if the entry has a `token` or `token_file` of its own,
 *     usable or not
 */
static gboolean
entry_has_token(const HostEntry *entry)
{
	return entry != NULL &&
	       (entry->token != NULL || entry->token_file != NULL);
}

/*
 * find_entry_for_address:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @want: a request address from url_base()
 *
 * For a request that does not say which host it is for.
 *
 * Returns: (transfer none) (nullable): the entry of @forge_type whose
 *     own API address covers @want, the longest one if several do
 */
static HostEntry *
find_entry_for_address(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *want
){
	HostEntry *found;
	gsize found_len;
	guint i;

	found = NULL;
	found_len = 0;
	for (i = 0; i < self->host_entries->len; i++) {
		g_autofree gchar *base = NULL;
		HostEntry *entry;

		entry = (HostEntry *)g_ptr_array_index(self->host_entries, i);
		if (entry->forge != forge_type)
			continue;

		base = entry_base(entry);
		if (base_covers(base, want) && strlen(base) > found_len) {
			found = entry;
			found_len = strlen(base);
		}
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
	    entry_has_token(find_host_entry(self, forge_type, host)))
		return host;

	default_host = (const gchar *)g_hash_table_lookup(
		self->default_hosts, forge_type_key(forge_type));
	if (default_host == NULL)
		default_host = gctl_config_get_default_host(self, forge_type);
	return default_host != NULL ? default_host : host;
}

/*
 * entry_token:
 * @entry: an entry for which entry_has_token() is %TRUE
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer none) (nullable): the entry's `token`, else the
 *     contents of its `token_file`, or %NULL with @error set
 */
static const gchar *
entry_token(
	HostEntry  *entry,
	GError    **error
){
	g_autoptr(GError) problem = NULL;
	g_autofree gchar *raw = NULL;
	g_autofree gchar *clean = NULL;
	g_autofree gchar *shown = NULL;
	gboolean from_file;

	shown = gctl_arg_for_message(entry->name);
	from_file = text_is_blank(entry->token);
	if (from_file && entry->token_file == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"the token of host '%s' (forges.%s.hosts) is empty",
			shown, forge_type_key(entry->forge));
		return NULL;
	}

	raw = from_file ? read_token_file(entry->token_file, &problem)
	                : g_strdup(entry->token);
	if (raw != NULL)
		clean = gctl_api_clean_token(raw, &problem);
	if (clean == NULL && !from_file) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"cannot use the token of host '%s' (forges.%s.hosts): %s",
			shown, forge_type_key(entry->forge),
			problem->message);
		return NULL;
	}
	if (clean == NULL) {
		g_autofree gchar *shown_file = NULL;

		shown_file = gctl_arg_for_message(entry->token_file);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"cannot use the token_file '%s' of host '%s' "
			"(forges.%s.hosts): %s",
			shown_file, shown,
			forge_type_key(entry->forge),
			problem != NULL ? problem->message
			                : "the file is empty");
		return NULL;
	}

	/* a file is read once per process */
	g_free(entry->token);
	entry->token = (gchar *)g_steal_pointer(&clean);
	return entry->token;
}

/*
 * entry_is_configured_default:
 * @self: a #GctlConfig
 * @entry: a host entry with a token of its own
 *
 * Whether the forge-level `api_url` is @entry's own address too.  It is
 * only the configured default_host's.  An ssh_host alias uses that
 * host's entry (see credential_host()); one with a token of its own is
 * another host.  A GITCTL_HOST_* override does not move the address to
 * another server.
 *
 * Returns: %TRUE if so
 */
static gboolean
entry_is_configured_default(
	GctlConfig      *self,
	const HostEntry *entry
){
	return gctl_same_host(entry->name,
		(const gchar *)g_hash_table_lookup(
			self->default_hosts, forge_type_key(entry->forge)));
}

/*
 * entry_serves:
 * @self: a #GctlConfig
 * @entry: a host entry
 * @want: a request address from url_base()
 *
 * Whether @entry's own token may go to @want: at or below its own
 * `api_url`, or without one the address of its name.  The configured
 * default host also has the forge-level `api_url`, and the address of
 * its ssh_host alias unless the alias has a token of its own.
 *
 * Returns: %TRUE if so
 */
static gboolean
entry_serves(
	GctlConfig      *self,
	const HostEntry *entry,
	const gchar     *want
){
	g_autofree gchar *own = NULL;
	g_autofree gchar *forge_base = NULL;
	g_autofree gchar *alias_base = NULL;
	const gchar *alias;

	own = entry_base(entry);
	if (base_covers(own, want))
		return TRUE;
	if (entry->api_url != NULL ||
	    !entry_is_configured_default(self, entry))
		return FALSE;

	forge_base = url_base(gctl_config_get_api_url(self, entry->forge));
	if (base_covers(forge_base, want))
		return TRUE;

	alias = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(entry->forge));
	if (text_is_blank(alias) ||
	    g_ascii_strcasecmp(entry->name,
	        credential_host(self, entry->forge, alias)) != 0)
		return FALSE;

	alias_base = derived_base(entry->forge, alias);
	return base_covers(alias_base, want);
}

/**
 * gctl_config_get_host_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` (or the contents of `token_file`) of the
 * `forges.<forge>.hosts` entry for @host.  An `ssh_host` whose own entry
 * has no token uses the entry of the configured `default_host`.  An
 * entry for @host under another forge does not count.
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
	HostEntry *entry;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	entry = find_host_entry(self, forge_type,
		credential_host(self, forge_type, host));
	if (!entry_has_token(entry))
		return NULL;

	return entry_token(entry, error);
}

/**
 * gctl_config_get_host_token_for_url:
 * @self: a #GctlConfig
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, or %NULL if it
 *     does not say
 * @url: the request URL
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` (or the contents of `token_file`) of the
 * `forges.<forge>.hosts` entry for @host, if @url is at or below that
 * entry's API address.  No other entry is looked at, even one with the
 * same address.  Without @host it is the default host's entry, else the
 * entry whose own address covers @url.
 *
 * The forge-level `api_url` is the address of the configured
 * `default_host`.  Another host with a token of its own, but no
 * `api_url`, would have its token sent there, so that is an error.  The
 * `ssh_host` is such a host if its own entry has a token; else it uses
 * the entry of the `default_host`.
 *
 * %NULL without @error means that the host has no token for @url.
 * %NULL with @error means that it has one which cannot be used; the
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
	HostEntry *entry;
	gboolean named;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	want = url_base(url);
	if (want == NULL)
		return NULL;

	named = !text_is_blank(host);
	if (!named)
		host = gctl_config_get_default_host(self, forge_type);
	entry = find_host_entry(self, forge_type,
		credential_host(self, forge_type, host));
	if (!named && (!entry_has_token(entry) ||
	               !entry_serves(self, entry, want)))
		entry = find_entry_for_address(self, forge_type, want);
	if (!entry_has_token(entry))
		return NULL;

	if (named && entry->api_url == NULL &&
	    gctl_config_get_api_url(self, forge_type) != NULL &&
	    !entry_is_configured_default(self, entry)) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(entry->name);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"host '%s' (forges.%s.hosts) has a token of its own but "
			"no api_url, and forges.%s.api_url is the address of the "
			"default_host. Set api_url on the entry of '%s'",
			shown, forge_type_key(forge_type),
			forge_type_key(forge_type), shown);
		return NULL;
	}

	if (!entry_serves(self, entry, want))
		return NULL;

	return entry_token(entry, error);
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

	return !entry_has_token(find_host_entry(self, forge_type, host));
}

/*
 * forge_token_base:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @want: a request address from url_base()
 *
 * Returns: (transfer full) (nullable): the address the forge-level
 *     credential belongs to that covers @want, or %NULL
 */
static gchar *
forge_token_base(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *want
){
	g_autofree gchar *forge_base = NULL;
	const gchar *named[2];
	guint i;

	forge_base = url_base(gctl_config_get_api_url(self, forge_type));
	if (base_covers(forge_base, want))
		return (gchar *)g_steal_pointer(&forge_base);

	named[0] = gctl_config_get_default_host(self, forge_type);
	named[1] = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	for (i = 0; i < G_N_ELEMENTS(named); i++) {
		g_autofree gchar *base = NULL;
		const HostEntry *entry;

		if (!gctl_config_host_takes_forge_token(self, forge_type,
		                                        named[i]))
			continue;

		/* an api_url of its own replaces the name's address */
		entry = find_host_entry(self, forge_type, named[i]);
		if (entry != NULL && entry->api_url != NULL)
			continue;

		base = derived_base(forge_type, named[i]);
		if (base_covers(base, want))
			return (gchar *)g_steal_pointer(&base);
	}

	return NULL;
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
 * sent to @url.  It belongs to one server, so @url must be at or below
 * one of:
 *
 * - the forge-level `api_url`
 * - the address derived from the default host, see
 *   gctl_config_get_default_host()
 * - the address derived from an explicit `ssh_host` alias of it
 *
 * Any other address does not get it, listed under `hosts` or built in.
 * Neither does a @host with a `token` or `token_file` of its own.  A
 * host with an `api_url` of its own gets it only if that is the same
 * address, scheme, host, port and path, and thus the same server.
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
	g_autofree gchar *base = NULL;
	const HostEntry *entry;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	want = url_base(url);
	if (want == NULL)
		return FALSE;

	entry = text_is_blank(host)
		? find_entry_for_address(self, forge_type, want)
		: find_host_entry(self, forge_type,
		      credential_host(self, forge_type, host));
	if (entry_has_token(entry))
		return FALSE;

	base = forge_token_base(self, forge_type, want);
	if (base == NULL)
		return FALSE;

	if (entry != NULL && entry->api_url != NULL) {
		g_autofree gchar *own = NULL;

		own = url_base(entry->api_url);
		return g_strcmp0(own, base) == 0;
	}

	return TRUE;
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
