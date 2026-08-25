# gitctl Command Reference

## Global Options

These options apply to all commands:

| Option | Short | Description |
|--------|-------|-------------|
| `--help` | `-h` | Show help |
| `--version` | `-v` | Show version |
| `--license` | | Show AGPLv3 license text |
| `--dry-run` | `-n` | Print commands without executing |
| `--verbose` | | Enable verbose output |
| `--output FORMAT` | `-o` | Output format: `table`, `json`, `yaml`, `csv` |
| `--forge TYPE` | `-f` | Force forge: `github`, `gitlab`, `forgejo`, `gitea` |
| `--remote NAME` | `-r` | Git remote to use (default: `origin`) |
| `--config PATH` | `-c` | Configuration file path |

## Output Formats

`--output` selects how resources are rendered:

| Format | Shape |
|--------|-------|
| `table` (default) | Per-resource-kind columns, e.g. `ID URL DIRECTION INTERVAL BRANCHES` for mirrors |
| `csv` | The same columns as `table`, with a header row |
| `json` | Common fields (`kind`, `number`, `title`, `state`, `url`, `created_at`, ...) plus an `extra` object |
| `yaml` | The same fields as `json`, with the forge-specific ones nested under `extra:` |

Fields that only exist on one forge -- a mirror's `interval` and
`branch_filter`, a CI run's `branch`, a webhook's `events` -- live in
the `extra` map rather than at the top level, so the common shape stays
the same across forges:

```bash
gitctl -o yaml mirror list
```

```yaml
kind: mirror
title: remote_mirror_ab12
state: ok
url: https://github.com/me/repo.git
extra:
  branch_filter: master,fix/*
  direction: push
  interval: 8h0m0s
  mirror_id: remote_mirror_ab12
  sync_on_commit: true
```

YAML values are quoted only when a plain scalar would not survive a
round trip (a value containing `: `, for instance), so `yq` reads the
output back unchanged.

## pr -- Pull Requests

### Verbs

| Verb | Description |
|------|-------------|
| `list` | List open pull requests |
| `get <number>` | View a single pull request |
| `create` | Create a new pull request |
| `edit <number>` | Edit an existing pull request |
| `close <number>` | Close a pull request |
| `reopen <number>` | Reopen a closed pull request |
| `merge <number>` | Merge a pull request |
| `checkout <number>` | Check out a PR branch locally |
| `comment <number>` | Comment on a pull request |
| `review <number>` | Review a pull request |
| `browse <number>` | Open pull request in web browser |

### Create Options

| Option | Description |
|--------|-------------|
| `--title TEXT` | PR title |
| `--body TEXT` | PR body / description |
| `--base BRANCH` | Target branch (default: repo default) |
| `--head BRANCH` | Source branch (default: current branch) |
| `--draft` | Create as draft |

### List Options

| Option | Description |
|--------|-------------|
| `--state STATE` | Filter: `open`, `closed`, `merged`, `all` |
| `--limit N` | Maximum number of results |
| `--author USER` | Filter by author |

### Examples

```bash
gitctl pr list                              # List open PRs
gitctl pr list --state all --limit 50       # List all PRs (max 50)
gitctl pr get 123                           # View PR #123
gitctl pr create --title "Add feature"      # Create a PR
gitctl pr create --title "WIP" --draft      # Create a draft PR
gitctl --dry-run pr merge 123               # Show merge command
gitctl -o json pr list                      # List PRs as JSON
gitctl pr checkout 42                       # Check out PR #42 locally
gitctl pr comment 123 --body "LGTM"        # Comment on PR #123
gitctl pr browse 123                        # Open PR #123 in browser
```

## issue -- Issues

### Verbs

| Verb | Description |
|------|-------------|
| `list` | List issues |
| `get <number>` | View a single issue |
| `create` | Create a new issue |
| `edit <number>` | Edit an existing issue |
| `close <number>` | Close an issue |
| `reopen <number>` | Reopen a closed issue |
| `comment <number>` | Comment on an issue |
| `browse <number>` | Open issue in web browser |

### Create Options

| Option | Description |
|--------|-------------|
| `--title TEXT` | Issue title |
| `--body TEXT` | Issue body / description |
| `--labels LABELS` | Comma-separated labels |
| `--assignee USER` | Assign to user |

### List Options

| Option | Description |
|--------|-------------|
| `--state STATE` | Filter: `open`, `closed`, `all` |
| `--limit N` | Maximum number of results |
| `--labels LABELS` | Filter by labels |
| `--author USER` | Filter by author |

### Examples

```bash
gitctl issue list                           # List open issues
gitctl issue list --state closed            # List closed issues
gitctl issue get 42                         # View issue #42
gitctl issue create --title "Bug report"    # Create an issue
gitctl issue close 42                       # Close issue #42
gitctl issue comment 42 --body "Fixed"      # Comment on issue #42
```

## repo -- Repositories

### Verbs

| Verb | Description |
|------|-------------|
| `list` | List repositories |
| `get [name]` | View repository details |
| `create <name>` | Create a new repository |
| `fork [owner/repo]` | Fork a repository |
| `clone <owner/repo>` | Clone a repository |
| `delete <name>` | Delete a repository |
| `browse` | Open repository in web browser |

### Create Options

| Option | Description |
|--------|-------------|
| `--private` | Create as private |
| `--description TEXT` | Repository description |
| `--mirror-to URL` | Push mirror to this URL after creation (repeatable) |
| `--mirror-branches LIST` | Restrict those mirrors to these branches (see `mirror`) |

### List Options

| Option | Description |
|--------|-------------|
| `--limit N` | Maximum number of results |
| `--visibility VIS` | Filter: `public`, `private`, `all` |

### Examples

```bash
gitctl repo list                            # List your repositories
gitctl repo get                             # View current repo details
gitctl repo create myproject --private      # Create a private repo
gitctl repo fork user/project               # Fork a repository
gitctl repo clone user/project              # Clone a repository
gitctl repo browse                          # Open repo in browser
```

## release -- Releases

### Verbs

| Verb | Description |
|------|-------------|
| `list` | List releases |
| `get <tag>` | View a single release |
| `create <tag>` | Create a new release |
| `delete <tag>` | Delete a release |

### Create Options

| Option | Description |
|--------|-------------|
| `--title TEXT` | Release title |
| `--body TEXT` | Release notes |
| `--draft` | Create as draft |
| `--prerelease` | Mark as pre-release |

### Examples

```bash
gitctl release list                         # List releases
gitctl release get v1.0.0                   # View release v1.0.0
gitctl release create v1.0.0 --title "1.0"  # Create a release
gitctl release delete v0.9.0               # Delete a release
```

## mirror -- Push Mirrors

Push mirrors keep a copy of the repository on another forge in sync. The
source forge does the pushing, so `mirror` verbs act on the forge the
current repository lives on.

### Verbs

| Verb | Description |
|------|-------------|
| `list` | List configured mirrors |
| `add` | Add a new mirror |
| `get <mirror-id>` | Show mirror details |
| `sync [mirror-id]` | Trigger synchronization |
| `remove <mirror-id>` | Remove a mirror (requires `--yes`) |

### List Output

| Column | Meaning |
|--------|---------|
| `ID` | The identifier `get`, `sync`, and `remove` take |
| `URL` | Remote address being pushed to |
| `DIRECTION` | Always `push` for these endpoints |
| `INTERVAL` | Sync interval (Forgejo/Gitea only; GitLab schedules its own) |
| `BRANCHES` | The branch filter in force |

The `ID` differs by forge, because the APIs do:

- **Forgejo / Gitea** key push mirrors by their remote name, e.g.
  `remote_mirror_ab12` -- there is no numeric ID
- **GitLab** keys remote mirrors by a numeric ID, e.g. `101486`

`BRANCHES` shows `(all)` when no filter is set, `(protected)` for a
GitLab mirror restricted to protected branches, and otherwise the filter
itself -- the glob list on Forgejo, the regex on GitLab.

`state` (visible in `json`/`yaml` output) is `ok` or `error` on
Forgejo/Gitea, derived from whether the mirror recorded a `last_error`;
on GitLab it is GitLab's own `update_status`, e.g. `finished` or
`failed`. When a mirror has failed, the message is in `extra.last_error`.

### Add Options

| Option | Description |
|--------|-------------|
| `--url URL` | Remote repository URL (repeatable) |
| `--direction DIR` | `push` or `pull` (default: `push`) |
| `--interval INTERVAL` | Sync interval (default: `8h0m0s`) |
| `--sync-on-commit` | Sync on every push |
| `--branches LIST` | Only mirror these branches (default: all) |
| `--token TOKEN` | Auth token override for all destinations |
| `--username USER` | Username override for all destinations |
| `--no-create-repo` | Skip creating the destination repo |
| `--private` / `--public` | Visibility of created repos (default: match source) |

### Branch Filter

`--branches` takes a comma-separated list of branch names, each of which
may contain glob patterns. Spaces around names are trimmed, and the flag
may be repeated. Without it, every branch is mirrored.

```bash
gitctl mirror add --url <url> --branches master
gitctl mirror add --url <url> --branches 'master,fix/*'
gitctl mirror add --url <url> --branches master --branches 'fix/*'
```

`master,fix/*` mirrors `master` and `fix/add-foo`, but not
`security/fix-alpha`.

Forge support differs:

| Forge | Behavior |
|-------|----------|
| Forgejo | Native; sent as the mirror's `branch_filter` |
| GitLab | Translated to `mirror_branch_regex`, e.g. `^(master\|fix/.*)$` (Premium/Ultimate) |
| Gitea | Not supported by its API; a warning is printed and the filter is ignored |
| GitHub | No push mirror API at all |

`repo create` and `repo migrate` accept the same filter as
`--mirror-branches`, applied to every mirror they configure.

### Examples

```bash
gitctl mirror list                                   # List mirrors
gitctl -o yaml mirror list                           # Full mirror details
gitctl mirror add --url https://codeberg.org/me/repo.git
gitctl mirror add --url <url> --branches 'master,fix/*'
gitctl mirror add --url <url> --interval 1h0m0s --sync-on-commit
gitctl mirror sync                                   # Sync all mirrors
gitctl mirror remove 7 --yes                         # Remove mirror 7
gitctl --dry-run mirror add --url <url> --branches master
```

## api -- Raw API Requests

The `api` command does not use the verb dispatch pattern. Instead it passes a raw HTTP method and endpoint directly to the forge CLI's API interface.

### Usage

```
gitctl api <METHOD> <endpoint> [--body JSON]
```

### Examples

```bash
gitctl api GET /repos/{owner}/{repo}                  # Get repo info
gitctl api GET /repos/{owner}/{repo}/pulls             # List PRs via API
gitctl api POST /repos/{owner}/{repo}/issues \
    --body '{"title":"Bug","body":"Details"}'           # Create issue via API
gitctl -o json api GET /user                           # Get authenticated user
```

## config -- Configuration

The `config` command operates on the local gitctl configuration file (`~/.config/gitctl/config.yaml`).

### Verbs

| Verb | Description |
|------|-------------|
| `list` | Show all configuration values |
| `get <key>` | Get a single configuration value |
| `set <key> <value>` | Set a configuration value |

### Examples

```bash
gitctl config list                          # Show all config
gitctl config get output                    # Get default output format
gitctl config set output json               # Set default output to JSON
gitctl config set default_forge gitlab      # Set default forge to GitLab
```
