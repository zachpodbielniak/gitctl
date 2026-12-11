# gitctl -- Project Instructions

## Build

```bash
make                    # Release build
make DEBUG=1            # Debug build
make DEBUG=1 ASAN=1     # AddressSanitizer
make test               # Run tests
make show-config        # Show build configuration
make check-deps         # Verify dependencies
make install-deps       # Auto-install dependencies
```

## Versioning

The version lives in `config.mk` (`VERSION_MAJOR`, `VERSION_MINOR`,
`VERSION_MICRO`) and every release on master carries an annotated tag
`v<MAJOR>.<MINOR>.<MICRO>` (e.g. `v0.2.2`) on the commit that sets it.
`v0.2.2` is the first release tag; earlier versions were never tagged.
`v0.2.1` was pushed by mistake on a commit whose `config.mk` still says
0.2.0: it is not a release, and it stays (pushed tags never move). The
`#+version:` header of `README.org` and `docs/*.org` follows `config.mk`
and changes in the same commit.

- **Micro** (+1): every change landing on master that changes what is
  built: bug fixes, patches, small features, new options or verbs on an
  existing noun, polish (`fix`, `perf`, small `feat`, `refactor`). Changes
  that touch only docs, tests or tooling (`docs`, `test`, `ci`, `chore`)
  do not bump; they ride with the next release.
- **Minor** (+1, micro back to 0): a major feature (a new noun, a new forge
  module, a new kind of integration), or anything that breaks
  compatibility: a CLI verb, flag or output shape, a config key, the C
  API or ABI of `libgitctl`, the `GctlForge` / `GctlModule` interface that
  forge modules implement, or the GIR API.
- **Major**: never bumped without asking the user first.
- The library soname (`libgitctl-1.0.so.<MAJOR>`) and GIR namespace
  (`Gitctl-1.0`) carry `API_VERSION`, which is separate and changes only
  with an incompatible API generation.

One bump per landing, the highest kind it contains: a run of commits that
lands together bumps once (minor if any is a major feature, else micro).

- **Every landing is released at once.** Each landing on master that
  changes the build bumps, is tagged and is pushed immediately with its
  tag; nothing that changes the build waits on master untagged. Tag only
  after `make clean all`, `make DEBUG=1 clean all test` and
  `make DEBUG=1 ASAN=1 clean all test` pass with zero warnings; a fix a
  later run needs lands as its own micro.
- **Merging a worktree branch** (the usual case here: work happens in
  `trees/<branch>`): bump in the merge commit itself, so the tag marks the
  merge and the branch never carries a version:

  ```bash
  git merge --no-ff --no-commit fix/my-branch
  $EDITOR config.mk README.org docs/*.org  # bump VERSION_MICRO (or MINOR) and #+version:
  make clean all && make DEBUG=1 clean all test && make DEBUG=1 ASAN=1 clean all test
  git commit                               # the message names the new version
  git tag -a v0.2.3 -m 'v0.2.3'
  git push origin master v0.2.3
  ```

- **Working directly on master** (a small change with no branch): bump
  `config.mk` in the change's own commit, or for a run of commits in the
  last one, then tag that commit and push it with the tag.
- Tag only a commit whose `config.mk` matches the tag, after its build and
  tests pass; never move or delete a pushed tag; a broken release is fixed
  by the next micro.
- **Dependencies are pinned deliberately.** `deps/yaml-glib` is a submodule
  pinned to a commit (to a tag once yaml-glib tags its releases); it moves
  only in its own commit (`build(deps): yaml-glib <tag or sha> -- why`),
  after the suite passes against the new pin. A change needed in yaml-glib
  lands there first, then is pinned here.
- A version bump is always pushed with its tag. Anything else still waits
  for the user to ask.

## Things to NEVER do
- run `local_postgres drop` . never do this, instead prompt me to run `psql`. ALWAYS ask for permission to run psql commands.

## Code Style

- C standard: `-std=gnu89` (K&R-compatible)
- Comments: `/* */` only -- never `//`
- Indentation: TAB (4-space width)
- Naming: `Gctl` PascalCase for types, `gctl_snake_case()` for functions, `GCTL_UPPER_CASE` for macros
- Memory: use `g_autoptr()`, `g_steal_pointer()` -- avoid manual ref/unref where possible
- Headers: include only `<gitctl.h>` -- individual headers have `GCTL_INSIDE` guards
- GObject Introspection: all public API must have GTK-Doc comments with transfer/nullable annotations

## Architecture

- Noun-verb command pattern: `gitctl <noun> <verb> [args] [flags]`
- Forge backends are loadable modules (.so) in modules/
- Each module extends GctlModule and implements GctlForge interface
- GctlHttpClient sends forge REST requests with dry-run support
- GctlExecutor still runs local git (clone, checkout, commit)
- GctlContextResolver auto-detects forge from git remote URL

## Key Files

- `src/gitctl.h` -- Umbrella header (include only this)
- `src/gitctl-types.h` -- Forward declarations
- `src/gitctl-enums.h` -- Enum types (GctlForgeType, GctlVerb, etc.)
- `src/gitctl-error.h` -- Error domain and codes
- `src/main.c` -- Entry point with noun dispatch table
- `src/interfaces/gitctl-forge.h` -- Core forge interface
- `src/core/gitctl-executor.h` -- Subprocess executor with dry-run
- `src/core/gitctl-context-resolver.h` -- Forge auto-detection
- `config.mk` -- Build configuration
- `rules.mk` -- Build rules
- `Makefile` -- Build orchestration

## Testing

- Framework: GLib GTest (`g_test_*`)
- Test files: `tests/test-*.c`
- Run: `make test` or `LD_LIBRARY_PATH=build/debug ./build/debug/test-app`
