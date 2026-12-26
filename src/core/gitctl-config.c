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
	/* by GctlForgeType: a file loaded so far has a server key for it */
	gboolean          server_said[GCTL_FORGE_TYPE_GITEA + 1];
	/* likewise: with a value.  Neither is ever taken back */
	gboolean          server_given[GCTL_FORGE_TYPE_GITEA + 1];
	/* the config names the default host, by default_host or hosts */
	gboolean          default_named[GCTL_FORGE_TYPE_GITEA + 1];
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

/*
 * builtin_host:
 * @forge_type: a forge
 *
 * Returns: (transfer none) (nullable): the host gitctl knows for
 *     @forge_type without a config, which is also its default host
 */
static const gchar *
builtin_host(GctlForgeType forge_type)
{
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:  return "github.com";
	case GCTL_FORGE_TYPE_GITLAB:  return "gitlab.com";
	case GCTL_FORGE_TYPE_FORGEJO: return "codeberg.org";
	default:                      return NULL;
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
 * reset_forge:
 * @self: a #GctlConfig
 * @ft: the forge to reset
 *
 * Makes everything @self knows about @ft what it is without a config:
 * no token, token_file, api_url or ssh_host, and only the built-in host,
 * if there is one.  Other forges are left as they are.
 */
static void
reset_forge(
	GctlConfig    *self,
	GctlForgeType  ft
){
	const gchar *key;
	const gchar *host;
	HostEntry *entry;

	key = forge_type_key(ft);
	drop_hosts_for_forge(self, ft);
	g_hash_table_remove(self->default_hosts, key);
	g_hash_table_remove(self->ssh_hosts, key);
	g_hash_table_remove(self->tokens, key);
	g_hash_table_remove(self->token_files, key);
	g_hash_table_remove(self->api_urls, key);
	self->default_named[ft] = FALSE;

	host = builtin_host(ft);
	if (host == NULL)
		return;

	/*
	 * In front of all others: of two forges that list a host the last
	 * one has it, and a built-in host never takes one from a config.
	 */
	entry = g_new0(HostEntry, 1);
	entry->forge = ft;
	entry->name = g_strdup(host);
	entry->builtin = TRUE;
	g_ptr_array_insert(self->host_entries, 0, entry);
	g_hash_table_insert(self->default_hosts, g_strdup(key),
	                    g_strdup(host));
}

/*
 * host_from_env:
 * @forge_type: a forge
 *
 * Returns: (transfer none) (nullable): the host that GITCTL_HOST_GITHUB,
 *     GITCTL_HOST_GITLAB, GITCTL_HOST_FORGEJO or GITCTL_HOST_GITEA
 *     names, %NULL if the variable of @forge_type is not set or empty
 */
static const gchar *
host_from_env(GctlForgeType forge_type)
{
	const gchar *name;
	const gchar *value;

	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:  name = "GITCTL_HOST_GITHUB";  break;
	case GCTL_FORGE_TYPE_GITLAB:  name = "GITCTL_HOST_GITLAB";  break;
	case GCTL_FORGE_TYPE_FORGEJO: name = "GITCTL_HOST_FORGEJO"; break;
	case GCTL_FORGE_TYPE_GITEA:   name = "GITCTL_HOST_GITEA";   break;
	default:                      return NULL;
	}

	value = g_getenv(name);
	return (value != NULL && *value != '\0') ? value : NULL;
}

/*
 * url_has_host:
 * @url: (nullable): an address
 * @host: a hostname
 *
 * Returns: %TRUE if @url is on @host, whatever its port and path
 */
static gboolean
url_has_host(
	const gchar *url,
	const gchar *host
){
	g_autoptr(GUri) uri = NULL;

	if (url == NULL)
		return FALSE;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_PATH, NULL);
	return uri != NULL && gctl_same_host(g_uri_get_host(uri), host);
}

/*
 * default_host_is_guess:
 * @self: a #GctlConfig
 * @ft: a forge
 *
 * The config may name a server of its own only by `api_url` or
 * `ssh_host`.  The default host is then still the built-in one, a public
 * server that the user did not name, and the forge's token is not meant
 * for it (VENTURE #990).
 *
 * An `ssh_host` below the built-in host's domain is that host's own, as
 * ssh.github.com is.  One without a dot is an alias from ~/.ssh/config,
 * which says nothing about the server.
 *
 * Returns: %TRUE if the default host is built in, and the config names
 *     another server
 */
static gboolean
default_host_is_guess(
	GctlConfig    *self,
	GctlForgeType  ft
){
	g_autofree gchar *domain = NULL;
	g_autofree gchar *lower = NULL;
	g_autofree gchar *own_url = NULL;
	g_autoptr(GUri) own = NULL;
	const gchar *host;
	const gchar *api_url;
	const gchar *ssh_host;

	host = builtin_host(ft);
	if (host == NULL || self->default_named[ft])
		return FALSE;

	api_url = (const gchar *)g_hash_table_lookup(
		self->api_urls, forge_type_key(ft));
	if (!text_is_blank(api_url)) {
		own_url = gctl_api_default_base(ft, host);
		own = g_uri_parse(own_url, G_URI_FLAGS_NONE, NULL);
		if (!url_has_host(api_url, host) &&
		    !url_has_host(api_url, g_uri_get_host(own)))
			return TRUE;
	}

	ssh_host = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(ft));
	if (text_is_blank(ssh_host) || strchr(ssh_host, '.') == NULL ||
	    gctl_same_host(ssh_host, host))
		return FALSE;
	lower = g_ascii_strdown(ssh_host, -1);
	domain = g_strconcat(".", host, NULL);
	return !g_str_has_suffix(lower, domain);
}

/*
 * moved_host:
 * @self: a #GctlConfig
 * @ft: a forge
 *
 * Whether GITCTL_HOST_* names another server than the config does.  The
 * forge-level `api_url` and the token in the config belong to the
 * config's server and do not follow the variable; the token variables
 * do (VENTURE #956).
 *
 * If the config has no name for its server, one that is the host of its
 * `api_url` is that server.  A config that names no server at all has
 * none to keep the token for.
 *
 * Returns: (transfer none) (nullable): the host in the variable, or
 *     %NULL if it is not set or names the config's own server
 */
static const gchar *
moved_host(
	GctlConfig    *self,
	GctlForgeType  ft
){
	const gchar *env;
	const gchar *named;
	const gchar *api_url;

	env = host_from_env(ft);
	if (env == NULL)
		return NULL;

	api_url = (const gchar *)g_hash_table_lookup(
		self->api_urls, forge_type_key(ft));
	named = default_host_is_guess(self, ft) ? NULL
		: (const gchar *)g_hash_table_lookup(
			self->default_hosts, forge_type_key(ft));
	if (named == NULL &&
	    (api_url != NULL ? url_has_host(api_url, env)
	                     : !default_host_is_guess(self, ft)))
		return NULL;
	if (gctl_same_host(env, named) ||
	    gctl_same_host(env, (const gchar *)g_hash_table_lookup(
	        self->ssh_hosts, forge_type_key(ft))))
		return NULL;
	return env;
}

/*
 * config_host:
 * @self: a #GctlConfig
 * @ft: a forge
 *
 * Returns: (transfer none) (nullable): the name of the config's own
 *     server, which GITCTL_HOST_* does not change if it names another
 */
static const gchar *
config_host(
	GctlConfig    *self,
	GctlForgeType  ft
){
	if (moved_host(self, ft) == NULL)
		return gctl_config_get_default_host(self, ft);
	return (const gchar *)g_hash_table_lookup(
		self->default_hosts, forge_type_key(ft));
}

/*
 * token_host:
 * @self: a #GctlConfig
 * @ft: a forge
 * @from_env: %TRUE for the token variables, %FALSE for the config's token
 *
 * Returns: (transfer none) (nullable): the host that the forge-level
 *     token belongs to
 */
static const gchar *
token_host(
	GctlConfig    *self,
	GctlForgeType  ft,
	gboolean       from_env
){
	const gchar *moved;

	moved = moved_host(self, ft);
	if (moved != NULL && from_env)
		return moved;
	if (moved == NULL && host_from_env(ft) != NULL)
		return host_from_env(ft);
	return default_host_is_guess(self, ft) ? NULL
		: config_host(self, ft);
}

/*
 * parse_output_format:
 * @str: the output format string from the config file
 * @format: (out): where the format goes
 *
 * Returns: %TRUE if @str is a format; @format is left alone if not
 */
static gboolean
parse_output_format(
	const gchar      *str,
	GctlOutputFormat *format
){
	if (g_ascii_strcasecmp(str, "table") == 0)
		*format = GCTL_OUTPUT_FORMAT_TABLE;
	else if (g_ascii_strcasecmp(str, "json") == 0)
		*format = GCTL_OUTPUT_FORMAT_JSON;
	else if (g_ascii_strcasecmp(str, "yaml") == 0)
		*format = GCTL_OUTPUT_FORMAT_YAML;
	else if (g_ascii_strcasecmp(str, "csv") == 0)
		*format = GCTL_OUTPUT_FORMAT_CSV;
	else
		return FALSE;
	return TRUE;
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

	/* The built-in host of each forge */
	reset_forge(self, GCTL_FORGE_TYPE_GITHUB);
	reset_forge(self, GCTL_FORGE_TYPE_GITLAB);
	reset_forge(self, GCTL_FORGE_TYPE_FORGEJO);
	reset_forge(self, GCTL_FORGE_TYPE_GITEA);
}

/*
 * scalar_setting:
 * @root_map: the root #YamlMapping from the config file
 * @key: a top-level key whose value is a string
 *
 * A list or a mapping there is not used, and a warning says so.
 *
 * Returns: (transfer none) (nullable): the value, or %NULL if @key is
 *     missing, has no value or not a string
 */
static const gchar *
scalar_setting(
	YamlMapping *root_map,
	const gchar *key
){
	YamlNode *node;

	node = yaml_mapping_get_member(root_map, key);
	if (node == NULL || yaml_node_is_null(node))
		return NULL;
	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR) {
		g_warning("gitctl: '%s' is not a string, so it is not used",
		          key);
		return NULL;
	}
	return yaml_node_get_string(node);
}

/*
 * apply_scalar_overrides:
 * @self: a #GctlConfig
 * @root_map: the root #YamlMapping from the config file
 *
 * Reads optional top-level scalar keys ("output", "remote",
 * "default_branch", "default_forge") from @root_map and overrides the
 * corresponding fields on @self.  A missing key leaves the value of the
 * earlier files, and so does one that is not valid, with a warning.
 */
static void
apply_scalar_overrides(
	GctlConfig  *self,
	YamlMapping *root_map
){
	const gchar *val;

	/* output format */
	val = scalar_setting(root_map, "output");
	if (val != NULL &&
	    !parse_output_format(val, &self->default_output_format)) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(val);
		g_warning("gitctl: unknown output format '%s' in output, "
		          "keeping default (valid: table, json, yaml, csv)",
		          shown);
	}

	/* default remote */
	val = scalar_setting(root_map, "remote");
	if (val != NULL) {
		g_free(self->default_remote);
		self->default_remote = g_strdup(val);
	}

	/* default branch for new repos */
	val = scalar_setting(root_map, "default_branch");
	if (val != NULL) {
		g_free(self->default_branch);
		self->default_branch = g_strdup(val);
	}

	/* default forge */
	val = scalar_setting(root_map, "default_forge");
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
 * ServerKeys:
 * @default_host: (nullable): the value, %NULL without a usable one
 * @api_url: (nullable): likewise
 * @ssh_host: (nullable): likewise
 * @hosts: (nullable): the list, %NULL if `hosts` is not one
 * @hosts_not_list: %TRUE if `hosts` has a value that is not a list
 * @first_unusable: %TRUE if an entry before the first host has a URL as its
 *   name
 * @n_hosts: how many entries of @hosts have a hostname
 * @present: (nullable): the names of the keys that are there, with or
 *     without a value, for a message
 *
 * What one forge's section says about the forge's server.  The strings
 * and the list belong to the section, @present to the caller.
 */
typedef struct {
	const gchar  *default_host;
	const gchar  *api_url;
	const gchar  *ssh_host;
	YamlSequence *hosts;
	gboolean      hosts_not_list;
	gboolean      first_unusable;
	guint         n_hosts;
	gchar        *present;
} ServerKeys;

/*
 * hosts_entry_name:
 * @hosts: a `hosts` list
 * @index: which entry
 *
 * An entry is a hostname or a mapping with a `host` key.
 *
 * Returns: (transfer none) (nullable): the hostname as written, or %NULL
 */
static const gchar *
hosts_entry_name(
	YamlSequence *hosts,
	guint         index
){
	YamlMapping *host_map;

	host_map = yaml_sequence_get_mapping_element(hosts, index);
	if (host_map != NULL)
		return yaml_mapping_get_string_member(host_map, "host");

	return yaml_sequence_get_string_element(hosts, index);
}

/*
 * is_hostname:
 * @name: (nullable): the hostname of a `hosts` entry as written
 *
 * A URL or a path there never matches a remote, and the address made of
 * it names another server: https://https://HOST/ is on a host "https".
 *
 * Returns: %TRUE if @name can be a hostname, with or without a port
 */
static gboolean
is_hostname(const gchar *name)
{
	return !text_is_blank(name) && strchr(name, '/') == NULL;
}

/*
 * read_server_keys:
 * @forge_map: one forge's section
 * @keys: (out caller-allocates): what it says; free @present
 *
 * A section counts as naming a server if it has any of the four keys,
 * also without a value: @present is then not %NULL.  A key without a
 * usable value must not leave the section with the server, and so the
 * tokens, of an earlier file.
 */
static void
read_server_keys(
	YamlMapping *forge_map,
	ServerKeys  *keys
){
	static const gchar * const names[] = {
		"hosts", "default_host", "api_url", "ssh_host"
	};
	g_autoptr(GString) present = NULL;
	YamlNode *node;
	guint i;

	memset(keys, 0, sizeof(*keys));
	present = g_string_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		if (!yaml_mapping_has_member(forge_map, names[i]))
			continue;
		g_string_append_printf(present, "%s'%s'",
		                       present->len > 0 ? ", " : "", names[i]);
	}
	if (present->len == 0)
		return;
	keys->present = g_string_free(
		(GString *)g_steal_pointer(&present), FALSE);

	keys->default_host = yaml_mapping_get_string_member(
		forge_map, "default_host");
	if (text_is_blank(keys->default_host))
		keys->default_host = NULL;
	keys->api_url = yaml_mapping_get_string_member(forge_map, "api_url");
	if (text_is_blank(keys->api_url))
		keys->api_url = NULL;
	keys->ssh_host = yaml_mapping_get_string_member(forge_map, "ssh_host");
	if (text_is_blank(keys->ssh_host))
		keys->ssh_host = NULL;

	node = yaml_mapping_get_member(forge_map, "hosts");
	if (node == NULL || yaml_node_is_null(node))
		return;
	keys->hosts = yaml_node_get_sequence(node);
	if (keys->hosts == NULL) {
		keys->hosts_not_list = TRUE;
		return;
	}
	for (i = 0; i < yaml_sequence_get_length(keys->hosts); i++) {
		const gchar *name;

		name = hosts_entry_name(keys->hosts, i);
		if (is_hostname(name))
			keys->n_hosts++;
		else if (keys->n_hosts == 0 && !text_is_blank(name))
			keys->first_unusable = TRUE;
	}
}

/*
 * hosts_list_is_empty:
 * @keys: what a section says about the server
 *
 * Returns: %TRUE if `hosts` is a list without entries.  A `hosts` key
 *     without a value is no list.
 */
static gboolean
hosts_list_is_empty(const ServerKeys *keys)
{
	return keys->hosts != NULL &&
	       yaml_sequence_get_length(keys->hosts) == 0;
}

/*
 * check_server_keys:
 * @self: a #GctlConfig, with the files before this one
 * @ft: the forge
 * @name: its key in this file
 * @forge_map: its section
 * @path: the file's path, for the message
 * @error: (nullable): return location for a #GError
 *
 * Refuses a section after which gitctl would use the built-in server
 * although the user named another one:
 *
 * - `hosts` is not a list, and no `default_host` says which server is
 *   meant.  `api_url` does not help: the forge's token belongs to the
 *   default host, which would be the built-in one.
 * - The first entry of `hosts` is a URL, and there is no `default_host`.
 *    The first host is the default one, which gets the
 *   forge's token.  With that entry skipped it would be another server.
 * - An earlier file said something about the server.  This section
 *   replaces that, and has no usable value itself.  `ssh_host` is only
 *   a second name of the default host.
 *
 * `hosts: []` alone may follow files that gave no value for the server
 * either.  The forge has no default host then, so no token of it is sent
 * anywhere.  The default config has that for gitea, and one copy of it
 * must load on top of another.  With an `ssh_host`, or after one, it is
 * refused like the rest.
 *
 * No value is in the message, since it may be a URL with a password.
 *
 * Returns: %TRUE if the section can be applied, %FALSE with @error set
 */
static gboolean
check_server_keys(
	GctlConfig     *self,
	GctlForgeType   ft,
	const gchar    *name,
	YamlMapping    *forge_map,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *present = NULL;
	g_autofree gchar *shown_name = NULL;
	g_autofree gchar *shown_path = NULL;
	ServerKeys keys;

	read_server_keys(forge_map, &keys);
	present = keys.present;
	if (present == NULL)
		return TRUE;

	if (keys.hosts_not_list && keys.default_host == NULL) {
		shown_name = gctl_arg_for_message(name);
		shown_path = gctl_arg_for_message(path);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "'forges.%s.hosts' is not a list, so it is not known "
		            "which server is meant; write it as 'hosts: [NAME]': "
		            "%s", shown_name, shown_path);
		return FALSE;
	}

	if (keys.first_unusable && keys.default_host == NULL) {
		shown_name = gctl_arg_for_message(name);
		shown_path = gctl_arg_for_message(path);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "the first entry of 'forges.%s.hosts' is not a "
		            "hostname, so it is not known which server gets the "
		            "token of the forge; write it as HOST or "
		            "{ host: HOST, api_url: URL }, or add "
		            "'default_host': %s", shown_name, shown_path);
		return FALSE;
	}

	if (!self->server_said[ft] || keys.default_host != NULL ||
	    keys.api_url != NULL || keys.n_hosts > 0)
		return TRUE;

	if (hosts_list_is_empty(&keys) && keys.ssh_host == NULL &&
	    !self->server_given[ft])
		return TRUE;

	shown_name = gctl_arg_for_message(name);
	shown_path = gctl_arg_for_message(path);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
	            "'forges.%s' has %s, which replaces the server of an "
	            "earlier configuration file, but it names no server; add "
	            "'hosts: [NAME]', 'default_host' or 'api_url', or remove "
	            "%s: %s", shown_name, present, present, shown_path);
	return FALSE;
}

/*
 * refuse:
 * @path: the file's path
 * @error: (nullable): return location for a #GError
 * @format: what is wrong with it, without any value of the file
 *
 * Sets @error to say that the file at @path is not used.
 *
 * Returns: %FALSE
 */
static gboolean refuse(const gchar *path, GError **error,
	const gchar *format, ...) G_GNUC_PRINTF(3, 4);

static gboolean
refuse(
	const gchar  *path,
	GError      **error,
	const gchar  *format,
	...
){
	g_autofree gchar *shown = NULL;
	g_autofree gchar *problem = NULL;
	va_list args;

	va_start(args, format);
	problem = g_strdup_vprintf(format, args);
	va_end(args);
	shown = gctl_arg_for_message(path);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
	            "%s: %s", problem, shown);
	return FALSE;
}

/*
 * check_address_values:
 * @map: a forge's section or an entry of its `hosts`
 * @where: what to call it in a message
 * @keys: (array zero-terminated=1): keys that say which server is meant
 * @path: the file's path, for the message
 * @error: (nullable): return location for a #GError
 *
 * A value that cannot be read must not be skipped: the built-in server
 * would be used, with the token next to it (VENTURE #988).  The same
 * goes for a merge key, which yaml-glib gives like any other key.
 *
 * Returns: %TRUE if each of @keys is missing, empty or a string
 */
static gboolean
check_address_values(
	YamlMapping          *map,
	const gchar          *where,
	const gchar * const  *keys,
	const gchar          *path,
	GError              **error
){
	guint i;

	if (yaml_mapping_has_member(map, "<<"))
		return refuse(path, error, "'%s' has the merge key '<<', which "
			"gitctl does not support; write the keys out", where);

	for (i = 0; keys[i] != NULL; i++) {
		YamlNode *node;

		node = yaml_mapping_get_member(map, keys[i]);
		if (node != NULL && !yaml_node_is_null(node) &&
		    yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
			return refuse(path, error, "'%s.%s' is not a string, so "
				"it is not known which server is meant",
				where, keys[i]);
	}
	return TRUE;
}

/*
 * check_section_values:
 * @name: the forge's key in this file
 * @forge_map: its section
 * @path: the file's path, for the message
 * @error: (nullable): return location for a #GError
 *
 * Returns: %TRUE if the section and all entries of its `hosts` pass
 *     check_address_values()
 */
static gboolean
check_section_values(
	const gchar  *name,
	YamlMapping  *forge_map,
	const gchar  *path,
	GError      **error
){
	static const gchar * const forge_keys[] = {
		"default_host", "api_url", "ssh_host", NULL
	};
	static const gchar * const entry_keys[] = { "host", "api_url", NULL };
	g_autofree gchar *shown = NULL;
	g_autofree gchar *where = NULL;
	YamlSequence *hosts;
	YamlNode *node;
	guint i;

	shown = gctl_arg_for_message(name);
	where = g_strconcat("forges.", shown, NULL);
	if (!check_address_values(forge_map, where, forge_keys, path, error))
		return FALSE;

	node = yaml_mapping_get_member(forge_map, "hosts");
	hosts = node != NULL ? yaml_node_get_sequence(node) : NULL;
	for (i = 0; hosts != NULL && i < yaml_sequence_get_length(hosts); i++) {
		g_autofree gchar *entry = NULL;
		YamlMapping *host_map;

		host_map = yaml_sequence_get_mapping_element(hosts, i);
		if (host_map == NULL)
			continue;
		entry = g_strdup_printf("%s.hosts[%u]", where, i);
		if (!check_address_values(host_map, entry, entry_keys, path,
		                          error))
			return FALSE;
	}
	return TRUE;
}

/*
 * add_unknown_keys:
 * @unknown: the names so far, to append to
 * @map: a mapping of the config file
 * @where: what to put before a key, such as "forges.github."
 * @known: (array zero-terminated=1): the keys gitctl reads
 */
static void
add_unknown_keys(
	GString             *unknown,
	YamlMapping         *map,
	const gchar         *where,
	const gchar * const *known
){
	guint i;

	for (i = 0; i < yaml_mapping_get_size(map); i++) {
		g_autofree gchar *shown = NULL;
		const gchar *key;

		key = yaml_mapping_get_key(map, i);
		if (key == NULL || g_strv_contains(known, key))
			continue;
		shown = gctl_arg_for_message(key);
		g_string_append_printf(unknown, "%s'%s%s'",
			unknown->len > 0 ? ", " : "", where, shown);
	}
}

/*
 * warn_unknown_keys:
 * @root_map: the root #YamlMapping from the config file
 * @path: the file's path, for the message
 *
 * A misspelt key, such as `host` for `hosts`, leaves gitctl with another
 * server than the user meant.  The message has the keys, never a value.
 * A forge that is not known has a message of its own.
 */
static void
warn_unknown_keys(
	YamlMapping *root_map,
	const gchar *path
){
	static const gchar * const root_keys[] = {
		"output", "remote", "default_branch", "default_forge",
		"forges", "aliases", NULL
	};
	static const gchar * const forge_keys[] = {
		"hosts", "default_host", "api_url", "ssh_host", "token",
		"token_file", "cli", NULL
	};
	static const gchar * const entry_keys[] = {
		"host", "api_url", "token", "token_file", NULL
	};
	g_autoptr(GString) unknown = NULL;
	g_autofree gchar *shown = NULL;
	YamlMapping *forges_map;
	guint i;
	guint j;

	unknown = g_string_new(NULL);
	add_unknown_keys(unknown, root_map, "", root_keys);

	forges_map = yaml_mapping_has_member(root_map, "forges")
		? yaml_mapping_get_mapping_member(root_map, "forges") : NULL;
	for (i = 0; forges_map != NULL &&
	            i < yaml_mapping_get_size(forges_map); i++) {
		g_autofree gchar *where = NULL;
		const gchar *name;
		YamlMapping *forge_map;
		YamlSequence *hosts;
		YamlNode *node;

		name = yaml_mapping_get_key(forges_map, i);
		node = yaml_mapping_get_value(forges_map, i);
		forge_map = node != NULL ? yaml_node_get_mapping(node) : NULL;
		if (forge_map == NULL ||
		    gctl_forge_type_from_string(name) == GCTL_FORGE_TYPE_UNKNOWN)
			continue;

		where = g_strdup_printf("forges.%s.", name);
		add_unknown_keys(unknown, forge_map, where, forge_keys);

		node = yaml_mapping_get_member(forge_map, "hosts");
		hosts = node != NULL ? yaml_node_get_sequence(node) : NULL;
		for (j = 0; hosts != NULL &&
		            j < yaml_sequence_get_length(hosts); j++) {
			g_autofree gchar *entry = NULL;
			YamlMapping *host_map;

			host_map = yaml_sequence_get_mapping_element(hosts, j);
			if (host_map == NULL)
				continue;
			entry = g_strdup_printf("%shosts[%u].", where, j);
			add_unknown_keys(unknown, host_map, entry, entry_keys);
		}
	}

	if (unknown->len == 0)
		return;
	shown = gctl_arg_for_message(path);
	g_printerr("warning: not known, so not used: %s: %s\n",
	           unknown->str, shown);
}

/*
 * check_forges:
 * @self: a #GctlConfig, with the files before this one
 * @root_map: the root #YamlMapping from the config file
 * @path: the file's path, for the message
 * @error: (nullable): return location for a #GError
 *
 * Forge names compare without regard to case, so `forgejo` and `Forgejo`
 * are two sections for one forge.  They would be combined, and the token
 * of one sent to the server of the other.  A key written twice in the
 * same way does not get here: yaml-glib keeps only the last value, and
 * nothing of the earlier one.
 *
 * Each section must also pass check_section_values() and
 * check_server_keys().  One that is not a mapping would be skipped, and
 * the token variables go to the built-in server (VENTURE #988).
 *
 * Returns: %TRUE if the "forges" of the file can be applied, %FALSE with
 *     @error set
 */
static gboolean
check_forges(
	GctlConfig   *self,
	YamlMapping  *root_map,
	const gchar  *path,
	GError      **error
){
	const gchar *seen[GCTL_FORGE_TYPE_GITEA + 1] = { NULL };
	YamlMapping *forges_map;
	YamlNode *forge_node;
	guint n_forges;
	guint i;

	if (!yaml_mapping_has_member(root_map, "forges"))
		return TRUE;

	forge_node = yaml_mapping_get_member(root_map, "forges");
	if (forge_node == NULL || yaml_node_is_null(forge_node))
		return TRUE;
	forges_map = yaml_node_get_mapping(forge_node);
	if (forges_map == NULL)
		return refuse(path, error, "'forges' is not a mapping of forge "
			"names; write it as 'forges: { NAME: { hosts: [HOST] } }'");

	n_forges = yaml_mapping_get_size(forges_map);
	for (i = 0; i < n_forges; i++) {
		const gchar *name;
		YamlMapping *forge_map;
		GctlForgeType ft;

		name = yaml_mapping_get_key(forges_map, i);
		ft = gctl_forge_type_from_string(name);
		if (ft == GCTL_FORGE_TYPE_UNKNOWN)
			continue;

		if (seen[ft] != NULL) {
			g_autofree gchar *shown_path = NULL;
			g_autofree gchar *shown_first = NULL;
			g_autofree gchar *shown_name = NULL;

			shown_path = gctl_arg_for_message(path);
			shown_first = gctl_arg_for_message(seen[ft]);
			shown_name = gctl_arg_for_message(name);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
			            "Configuration file has two sections for one "
			            "forge, 'forges.%s' and 'forges.%s'; make them "
			            "one: %s", shown_first, shown_name, shown_path);
			return FALSE;
		}
		seen[ft] = name;

		forge_node = yaml_mapping_get_value(forges_map, i);
		if (forge_node == NULL || yaml_node_is_null(forge_node))
			continue;
		forge_map = yaml_node_get_mapping(forge_node);
		if (forge_map == NULL)
			return refuse(path, error, "'forges.%s' is not a mapping; "
				"write it as '%s: { hosts: [HOST] }'", name, name);
		if (!check_section_values(name, forge_map, path, error) ||
		    !check_server_keys(self, ft, name, forge_map, path, error))
			return FALSE;
	}

	return TRUE;
}

/*
 * has_forge_token:
 * @self: a #GctlConfig
 * @ft: a forge
 *
 * Returns: %TRUE if @self has a token or token_file for @ft or for one
 *     of its hosts.  One without a value does not count.
 */
static gboolean
has_forge_token(
	GctlConfig    *self,
	GctlForgeType  ft
){
	const gchar *key;
	guint i;

	key = forge_type_key(ft);
	if (!text_is_blank((const gchar *)g_hash_table_lookup(
	        self->tokens, key)) ||
	    !text_is_blank((const gchar *)g_hash_table_lookup(
	        self->token_files, key)))
		return TRUE;

	for (i = 0; i < self->host_entries->len; i++) {
		const HostEntry *entry;

		entry = (const HostEntry *)g_ptr_array_index(
			self->host_entries, i);
		if (entry->forge == ft &&
		    (!text_is_blank(entry->token) ||
		     !text_is_blank(entry->token_file)))
			return TRUE;
	}

	return FALSE;
}

/*
 * apply_forges_override:
 * @self: a #GctlConfig
 * @root_map: the root #YamlMapping from the config file
 * @path: the file's path, for messages
 *
 * Reads the optional "forges" mapping, which check_forges() has passed.  For each forge entry the
 * function:
 *   - Forgets what earlier files said about the forge if the entry
 *     names a server, see read_server_keys().  A token belongs to
 *     the server it was given for.
 *   - Looks up "hosts" (a sequence of strings or mappings).  When
 *     the key is present it replaces the built-in hosts for that
 *     forge, then adds one HostEntry per host.
 *   - Warns about a "cli" key: forge CLI tools are no longer used.
 *   - Says that a `hosts` which is not a list is not used.  There is a
 *     `default_host` then, or check_server_keys() refused the file.
 *   - Says for which forges a token of an earlier file is dropped and
 *     none is in its place.
 *
 * Unrecognised forge names are skipped with a warning.
 */
static void
apply_forges_override(
	GctlConfig  *self,
	YamlMapping *root_map,
	const gchar *path
){
	g_autoptr(GString) not_lists = NULL;
	g_autoptr(GString) dropped = NULL;
	gboolean had_token[GCTL_FORGE_TYPE_GITEA + 1] = { FALSE };
	YamlMapping *forges_map;
	guint        n_forges;
	guint        i;

	if (!yaml_mapping_has_member(root_map, "forges"))
		return;

	forges_map = yaml_mapping_get_mapping_member(root_map, "forges");
	if (forges_map == NULL)
		return;

	not_lists = g_string_new(NULL);
	n_forges = yaml_mapping_get_size(forges_map);

	for (i = 0; i < n_forges; i++) {
		g_autofree gchar *present = NULL;
		ServerKeys     keys;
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

		/* another file's token must not go to this file's server */
		read_server_keys(forge_map, &keys);
		present = keys.present;
		if (present != NULL) {
			had_token[ft] = has_forge_token(self, ft);
			reset_forge(self, ft);
			self->server_said[ft] = TRUE;
			if (keys.default_host != NULL || keys.api_url != NULL ||
			    keys.ssh_host != NULL || keys.hosts_not_list ||
			    (keys.hosts != NULL && !hosts_list_is_empty(&keys)))
				self->server_given[ft] = TRUE;
		}
		if (keys.hosts_not_list)
			g_string_append_printf(not_lists, "%s'forges.%s.hosts'",
			                       not_lists->len > 0 ? ", " : "",
			                       forge_name);

		{
			const gchar *token;
			const gchar *token_file;
			const gchar *api_url;

			token = yaml_mapping_get_string_member(forge_map, "token");
			token_file = yaml_mapping_get_string_member(
				forge_map, "token_file");

			/*
			 * The two are one credential.  `token` wins over
			 * `token_file`, so an earlier file's `token` would
			 * hide the `token_file` of this one.
			 */
			if (token != NULL || token_file != NULL) {
				g_hash_table_remove(self->tokens,
				                    forge_type_key(ft));
				g_hash_table_remove(self->token_files,
				                    forge_type_key(ft));
			}

			if (token != NULL)
				g_hash_table_insert(self->tokens,
					g_strdup(forge_type_key(ft)),
					g_strdup(token));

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
				self->default_named[ft] = TRUE;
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
		hosts_seq = keys.hosts;
		if (hosts_seq == NULL)
			continue;

		/* Replace built-in hosts for this forge, not append to them. */
		drop_hosts_for_forge(self, ft);
		self->default_named[ft] = TRUE;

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
			host = hosts_entry_name(hosts_seq, j);
			host_map = yaml_sequence_get_mapping_element(hosts_seq, j);
			if (host_map != NULL) {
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
			}

			if (!text_is_blank(host) && !is_hostname(host)) {
				g_autofree gchar *shown = NULL;

				shown = gctl_arg_for_message(host);
				g_warning("gitctl: '%s' in forges.%s.hosts is not "
				          "a hostname, skipping; write only HOST or "
				          "HOST:PORT, and an address as api_url",
				          shown, forge_name);
			} else if (!text_is_blank(host)) {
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

	/* each forge has one section, so the new one is complete now */
	dropped = g_string_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(had_token); i++) {
		if (had_token[i] && !has_forge_token(self, (GctlForgeType)i))
			g_string_append_printf(dropped, "%s'forges.%s'",
				dropped->len > 0 ? ", " : "",
				forge_type_key((GctlForgeType)i));
	}
	if (dropped->len > 0) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(path);
		g_printerr("note: the hosts and tokens that earlier "
		           "configuration files have for %s are not used, "
		           "because this file names the server and has no token "
		           "for it: %s\n", dropped->str, shown);
	}

	/* an ssh_host does not say where the API is */
	for (i = 0; i < n_forges; i++) {
		g_autofree gchar *shown = NULL;
		const gchar *key;
		GctlForgeType ft;

		ft = gctl_forge_type_from_string(
			yaml_mapping_get_key(forges_map, i));
		key = forge_type_key(ft);
		if (ft == GCTL_FORGE_TYPE_UNKNOWN ||
		    g_hash_table_lookup(self->api_urls, key) != NULL ||
		    !default_host_is_guess(self, ft))
			continue;
		shown = gctl_arg_for_message(path);
		g_printerr("warning: 'forges.%s' has an 'ssh_host' that is not "
		           "of %s, and names no other server: requests go to %s "
		           "without a token; add 'default_host': %s\n",
		           key, builtin_host(ft), builtin_host(ft), shown);
	}

	/* one line for the file, and never the value */
	if (not_lists->len > 0) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(path);
		g_printerr("warning: %s is not a list, so only 'default_host' "
		           "says which server is meant; write it as "
		           "'hosts: [NAME]': %s\n",
		           not_lists->str, shown);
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
 * values @self has, built in or from a file loaded before, with those
 * found in the file.  Missing keys are silently ignored so partial
 * configuration files are perfectly valid.
 *
 * A forge's section that has any of `hosts`, `default_host`, `api_url`
 * and `ssh_host` names a server.  It replaces everything that earlier
 * files said about that forge, tokens included, so that no token goes to
 * a server it was not given for.  A section without them is combined
 * with the earlier ones.  If a token is dropped and the section has none
 * of its own, a note on stderr says so.
 *
 * It is an error if such a section replaces the server of an earlier
 * file but has no usable `hosts`, `default_host` or `api_url` (except
 * for `hosts: []` after files that gave no server either), if `hosts`
 * is not a list and there is no `default_host`, and if a file has two
 * sections for one forge (`forgejo` and `Forgejo`).  So it is if
 * `forges` or a forge's section is not a mapping, if `default_host`,
 * `api_url`, `ssh_host` or the `host` of an entry is not a string, if a
 * section or an entry has the merge key `<<`, and if there is a second
 * YAML document.  On any error @self stays as it was.
 *
 * Keys that gitctl does not read are named in a warning on stderr.
 *
 * A file that is not there is %GCTL_ERROR_CONFIG_NOT_FOUND.  Any other
 * error means that there is a file which cannot be used, or that nobody
 * can say whether there is one.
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
	g_autoptr(GError) read_error = NULL;
	YamlNode    *root;
	YamlMapping *root_map;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	/*
	 * Parse the YAML file.  Whether it is missing is taken from the
	 * attempt to read it: a look at the file system before that could
	 * say something else.
	 */
	parser = yaml_parser_new_immutable();
	if (!yaml_parser_load_from_file(parser, path, &read_error)) {
		if (g_error_matches(read_error, G_FILE_ERROR,
		                    G_FILE_ERROR_NOENT) ||
		    g_error_matches(read_error, G_FILE_ERROR,
		                    G_FILE_ERROR_NOTDIR))
			g_set_error(error, GCTL_ERROR,
			            GCTL_ERROR_CONFIG_NOT_FOUND,
			            "Configuration file does not exist: %s",
			            path);
		else
			g_propagate_error(error, (GError *)
				g_steal_pointer(&read_error));
		return FALSE;
	}

	/* Retrieve the root node; must be a mapping */
	root = yaml_parser_get_root(parser);
	if (root == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_EMPTY,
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

	/* All that can fail comes first: a refused file changes nothing */
	if (yaml_parser_get_n_documents(parser) > 1)
		return refuse(path, error, "Configuration file has more than one "
			"YAML document, and only the first would be read; remove "
			"the '---' between them");
	if (!check_forges(self, root_map, path, error))
		return FALSE;

	warn_unknown_keys(root_map, path);

	/* Apply overrides from the parsed YAML -- each helper tolerates
	 * missing keys so partial configs work fine. */
	apply_scalar_overrides(self, root_map);
	apply_forges_override(self, root_map, path);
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

	/*
	 * So does a default host that is not repeated under `hosts`: the
	 * config's, and then the one GITCTL_HOST_* names.  Which token goes
	 * there is for token_host() to say.
	 */
	for (i = 0; i < G_N_ELEMENTS(forge_types); i++) {
		ft = forge_types[i];
		if (gctl_same_host(hostname, (const gchar *)g_hash_table_lookup(
		        self->default_hosts, forge_type_key(ft))))
			return ft;
	}
	for (i = 0; i < G_N_ELEMENTS(forge_types); i++) {
		if (gctl_same_host(hostname, host_from_env(forge_types[i])))
			return forge_types[i];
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
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	/* the built-in host has its own address, not the config's */
	return (gctl_same_host(host, config_host(self, forge_type)) &&
	        !(gctl_same_host(host, builtin_host(forge_type)) &&
	          default_host_is_guess(self, forge_type))) ||
	       gctl_same_host(host, (const gchar *)g_hash_table_lookup(
	           self->ssh_hosts, forge_type_key(forge_type)));
}

const gchar *
gctl_config_get_default_host(
	GctlConfig   *self,
	GctlForgeType forge_type
){
	const gchar *env_val;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	/* the environment variable takes highest priority */
	env_val = host_from_env(forge_type);
	if (env_val != NULL)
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

const gchar *
gctl_config_get_moved_host(
	GctlConfig    *self,
	GctlForgeType  forge_type
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	return moved_host(self, forge_type);
}

const gchar *
gctl_config_get_server_name(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *name;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	name = config_host(self, forge_type);
	if (name != NULL &&
	    (gctl_same_host(host, name) ||
	     gctl_same_host(host, (const gchar *)g_hash_table_lookup(
	         self->ssh_hosts, forge_type_key(forge_type)))))
		return name;
	return host;
}

const gchar *
gctl_config_get_ssh_name(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *alias;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	alias = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	if (alias != NULL &&
	    gctl_same_host(host, config_host(self, forge_type)))
		return alias;
	return host;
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
 * `default_host` and `ssh_host`) or when there is no host at all.  It
 * does not apply to another host that GITCTL_HOST_* names.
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

	if (host == NULL || host[0] == '\0') {
		host = moved_host(self, forge_type);
		if (host == NULL)
			return forge_api_url;
		entry = find_host_entry(self, forge_type, host);
		return entry != NULL ? entry->api_url : NULL;
	}

	/* the forge-level one is of the config's server, not of this one */
	if (gctl_same_host(host, moved_host(self, forge_type)))
		return NULL;

	if (entry != NULL ||
	    gctl_config_get_forge_for_host(self, host) == forge_type)
		return forge_api_url;

	if (gctl_same_host(host,
	        gctl_config_get_default_host(self, forge_type)) ||
	    gctl_same_host(host, gctl_config_get_ssh_host(self, forge_type)))
		return forge_api_url;

	return NULL;
}

gchar *
gctl_config_dup_web_prefix(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	static const gchar * const ends[] = { "/api/v4", "/api/v1", "/api/v3" };
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *with_port = NULL;
	const gchar *api_url;
	const gchar *start;
	gsize len;
	guint i;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	api_url = gctl_config_get_api_url_for_host(self, forge_type, host);
	uri = api_url != NULL ? g_uri_parse(api_url, G_URI_FLAGS_NONE, NULL)
	                      : NULL;
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;
	with_port = g_strdup_printf("%s:%d", g_uri_get_host(uri),
	                            g_uri_get_port(uri));
	if (!gctl_same_host(host, g_uri_get_host(uri)) &&
	    !gctl_same_host(host, with_port))
		return NULL;

	path = g_strdup(g_uri_get_path(uri));
	for (len = strlen(path); len > 0 && path[len - 1] == '/'; len--)
		path[len - 1] = '\0';
	for (i = 0; i < G_N_ELEMENTS(ends); i++) {
		if (!g_str_has_suffix(path, ends[i]))
			continue;
		path[strlen(path) - strlen(ends[i])] = '\0';
		start = path + strspn(path, "/");
		return *start != '\0' ? g_strdup(start) : NULL;
	}
	return NULL;
}

void
gctl_config_name_host_with_port(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *url,
	gchar         **host
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *named = NULL;

	g_return_if_fail(GCTL_IS_CONFIG(self));

	/* GUri has the scheme in lower case */
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_port(uri) <= 0 ||
	    (strcmp(g_uri_get_scheme(uri), "https") != 0 &&
	     strcmp(g_uri_get_scheme(uri), "http") != 0))
		return;

	named = g_strdup_printf("%s:%d", *host, g_uri_get_port(uri));
	if (gctl_config_get_forge_for_host(self, named) ==
	        GCTL_FORGE_TYPE_UNKNOWN &&
	    !gctl_config_has_host(self, forge_type, named))
		return;
	g_free(*host);
	*host = (gchar *)g_steal_pointer(&named);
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
 * decode_fully:
 * @path: an encoded path
 *
 * Decodes @path until nothing encoded is left in it: what a character
 * completes ("%25" and "2e") is decoded at once, so one pass is enough.
 * A '%' that encodes nothing stays, and so does "%00".
 *
 * Returns: (transfer full): the bytes, not always UTF-8
 */
static GString *
decode_fully(const gchar *path)
{
	GString *out;
	const gchar *p;

	out = g_string_sized_new(strlen(path));
	for (p = path; *p != '\0'; p++) {
		g_string_append_c(out, *p);
		while (out->len >= 3 && out->str[out->len - 3] == '%') {
			gint high;
			gint low;

			high = g_ascii_xdigit_value(out->str[out->len - 2]);
			low = g_ascii_xdigit_value(out->str[out->len - 1]);
			if (high < 0 || low < 0 || high + low == 0)
				break;
			g_string_truncate(out, out->len - 3);
			g_string_append_c(out, (gchar)(high * 16 + low));
		}
	}
	return out;
}

gboolean
gctl_config_path_has_dots(
	const gchar *path,
	gboolean     single
){
	/* '.', '/' and '\\' in more bytes than UTF-8 allows */
	static const struct {
		const gchar *bytes;
		const gchar *means;
	} overlong[] = {
		{ "\xc0\xae", "." },
		{ "\xc0\xaf", "/" },
		{ "\xc1\x9c", "\\" },
		{ "\xe0\x80\xae", "." },
		{ "\xe0\x80\xaf", "/" },
		{ "\xe0\x81\x9c", "\\" },
		{ "\xf0\x80\x80\xae", "." },
		{ "\xf0\x80\x80\xaf", "/" },
		{ "\xf0\x80\x81\x9c", "\\" }
	};
	g_autofree gchar *once = NULL;
	g_autoptr(GString) decoded = NULL;
	g_auto(GStrv) parts = NULL;
	guint i;

	/* nobody knows what a server makes of an invalid one */
	once = g_uri_unescape_string(path, NULL);
	if (once == NULL)
		return TRUE;

	decoded = decode_fully(path);
	for (i = 0; i < G_N_ELEMENTS(overlong); i++)
		g_string_replace(decoded, overlong[i].bytes,
			overlong[i].means, 0);

	parts = g_strsplit_set(decoded->str, "/\\", -1);
	for (i = 0; parts[i] != NULL; i++) {
		/* some servers cut the parameters of each component off */
		parts[i][strcspn(parts[i], ";")] = '\0';
		if (g_strcmp0(parts[i], "..") == 0 ||
		    (single && g_strcmp0(parts[i], ".") == 0))
			return TRUE;
	}
	return FALSE;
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
 * Returns: (transfer full) (nullable): the address, or %NULL.  A path
 *     with a ".." component, in any form that
 *     gctl_config_path_has_dots() knows, is no address.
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

	/*
	 * A gateway may decode the path before it looks for "..", so that
	 * a request goes to another forge than the text says (VENTURE #955).
	 */
	if (gctl_config_path_has_dots(g_uri_get_path(uri), FALSE))
		return NULL;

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
	    !gctl_same_host(entry->name, moved_host(self, forge_type)) &&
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

/*
 * host_takes_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 * @from_env: which forge-level token, see token_host()
 *
 * Returns: %TRUE if the token may be used for @host
 */
static gboolean
host_takes_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	gboolean       from_env
){
	host = credential_host(self, forge_type, host);
	return !text_is_blank(host) &&
	       gctl_same_host(host, token_host(self, forge_type, from_env)) &&
	       !entry_has_token(find_host_entry(self, forge_type, host));
}

/**
 * gctl_config_host_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 *
 * Says whether the forge-level credential of the config
 * (`forges.<forge>.token` or `token_file`) may be used for @host.  Only
 * the config's default host and its explicit `ssh_host` alias take it,
 * and only while the host has no `token` or `token_file` of its own.
 *
 * Returns: %TRUE if the forge-level credential may be used for @host
 */
gboolean
gctl_config_host_takes_forge_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	return host_takes_token(self, forge_type, host, FALSE);
}

gboolean
gctl_config_host_takes_env_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	return host_takes_token(self, forge_type, host, TRUE);
}

/*
 * forge_token_base:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @want: a request address from url_base()
 * @from_env: which forge-level token, see token_host()
 *
 * Returns: (transfer full) (nullable): the address the forge-level
 *     credential belongs to that covers @want, or %NULL
 */
static gchar *
forge_token_base(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *want,
	gboolean       from_env
){
	g_autofree gchar *forge_base = NULL;
	const gchar *named[2];
	gboolean moved;
	guint i;

	/* the variables' token has left the config's server */
	moved = from_env && moved_host(self, forge_type) != NULL;
	forge_base = url_base(gctl_config_get_api_url(self, forge_type));
	if (!moved && base_covers(forge_base, want))
		return (gchar *)g_steal_pointer(&forge_base);

	named[0] = token_host(self, forge_type, from_env);
	named[1] = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	for (i = 0; i < G_N_ELEMENTS(named); i++) {
		g_autofree gchar *base = NULL;
		const HostEntry *entry;

		if (!host_takes_token(self, forge_type, named[i], from_env))
			continue;

		/*
		 * An api_url of its own replaces the name's address.  Only
		 * somebody who names the host together with the token means
		 * that server.
		 */
		entry = find_host_entry(self, forge_type, named[i]);
		if (entry != NULL && entry->api_url != NULL) {
			if (!moved)
				continue;
			base = url_base(entry->api_url);
		} else {
			base = derived_base(forge_type, named[i]);
		}
		if (base_covers(base, want))
			return (gchar *)g_steal_pointer(&base);
	}

	return NULL;
}

/*
 * url_takes_token:
 * @self: a #GctlConfig
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 * @from_env: which forge-level token, see token_host()
 *
 * Returns: %TRUE if the token may go to @url
 */
static gboolean
url_takes_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *url,
	gboolean       from_env
){
	g_autofree gchar *want = NULL;
	g_autofree gchar *base = NULL;
	const HostEntry *entry;

	want = url_base(url);
	if (want == NULL)
		return FALSE;

	entry = text_is_blank(host)
		? find_entry_for_address(self, forge_type, want)
		: find_host_entry(self, forge_type,
		      credential_host(self, forge_type, host));
	if (entry_has_token(entry))
		return FALSE;

	base = forge_token_base(self, forge_type, want, from_env);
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
 * gctl_config_url_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 *
 * Says whether the forge-level credential of the config
 * (`forges.<forge>.token` or `token_file`) may be sent to @url.  It belongs to one server, so @url must be at or below
 * one of:
 *
 * - the forge-level `api_url`
 * - the address derived from the config's default host.  A built-in one
 *   does not count if the config names another server only by its
 *   `api_url` or `ssh_host`.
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
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	return url_takes_token(self, forge_type, host, url, FALSE);
}

gboolean
gctl_config_url_takes_env_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *url
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	return url_takes_token(self, forge_type, host, url, TRUE);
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

/*
 * compare_names:
 *
 * The GCompareFunc for an array of strings.
 */
static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

gchar **
gctl_config_list_aliases(GctlConfig *self)
{
	GPtrArray *names;
	GHashTableIter iter;
	gpointer name;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	names = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->aliases);
	while (g_hash_table_iter_next(&iter, &name, NULL))
		g_ptr_array_add(names, g_strdup((const gchar *)name));
	g_ptr_array_sort(names, compare_names);
	g_ptr_array_add(names, NULL);
	return (gchar **)g_ptr_array_free(names, FALSE);
}

/*
 * escape_comments:
 * @text: the text of an alias
 *
 * g_shell_parse_argv() takes a '#' at the start of a word for a comment,
 * and drops the rest.  In an alias it is a part of the command, such as
 * an issue number or a color, so each one outside of quotes gets a
 * backslash.
 *
 * Returns: (transfer full): @text without a comment for the parser
 */
static gchar *
escape_comments(const gchar *text)
{
	GString *out;
	const gchar *p;
	gchar quote;

	out = g_string_new(NULL);
	quote = '\0';
	for (p = text; *p != '\0'; p++) {
		if (quote == '\0' && *p == '#')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);

		/* no backslash escapes anything in single quotes */
		if (*p == '\\' && quote != '\'' && p[1] != '\0')
			g_string_append_c(out, *++p);
		else if (quote != '\0')
			quote = *p == quote ? '\0' : quote;
		else if (*p == '\'' || *p == '"')
			quote = *p;
	}
	return g_string_free(out, FALSE);
}

gboolean
gctl_config_split_alias(
	GctlConfig    *self,
	const gchar   *alias,
	gchar       ***words,
	GError       **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *shown = NULL;
	g_autoptr(GError) split_error = NULL;
	const gchar *value;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(alias != NULL && words != NULL, FALSE);

	*words = NULL;
	value = gctl_config_get_alias(self, alias);
	g_return_val_if_fail(value != NULL, FALSE);

	text = escape_comments(value);
	if (g_shell_parse_argv(text, NULL, words, &split_error))
		return TRUE;

	/* GLib's message has the whole text, which can have a token in it */
	shown = gctl_arg_for_message(alias);
	if (g_error_matches(split_error, G_SHELL_ERROR,
	                    G_SHELL_ERROR_EMPTY_STRING))
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "alias '%s' has no command", shown);
	else
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "alias '%s' has a quote or a backslash that is not "
		            "closed; its text is split like a shell command, so "
		            "write a plain ' as \"'\" or \\'", shown);
	return FALSE;
}
