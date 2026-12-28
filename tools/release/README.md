# kraft-release (internal; never released)

The public kraft repository holds one commit: the current release, with no
history. Each release replaces it. `kraft-release` builds that commit from
an internal branch, without the paths [`release.toml`](../../release.toml)
strips, and checks that no released file still points at them.

## Cutting a release

```
uv run --project tools/release kraft-release plan
uv run --project tools/release kraft-release cut
uv run --project tools/release kraft-release verify
git push --force-with-lease=main:<old> origin main     # printed by `cut`
```

1. **plan** lists what a release of `source` (default `next`, committed
   state only) would hold, and every leak: a released file that names a
   stripped file, or matches one of `release.toml`'s `[leaks]` patterns
   (references into the internal process documents). Fix each in the
   source branch and commit.
2. **cut** writes one parentless commit with that tree to the local
   `branch` (default `main`). It refuses while any leak stands, and refuses
   to write a branch that is checked out. Built in a private index, so the
   working tree and the current branch are never touched. When the tree is
   unchanged since the last cut, it writes nothing. It prints the previous
   commit (to restore it) and the push command.
3. **verify** exports the release commit to `build-release/<commit>/` and,
   from that copy alone, runs `kraft-validate docs-check` and a level
   (`--level`, default `smoke`). `DEPS_MODE=remote`, so every dependency is
   fetched from its public repository, as it is for anyone who clones the
   release. It needs network access.
4. **push** is yours: `kraft-release` never pushes. `--force-with-lease`
   refuses if the public branch moved since you last fetched it.

To try a release without touching `main`, cut to another branch:
`kraft-release cut --branch release-preview`, then
`kraft-release verify --branch release-preview`.

## Dependencies in a release

The release carries no dependency code. `deps/deps.cmake` names each
dependency's public repository and branch (`main`), and
the shared DepsManager
([`cmake/deps-manager/DepsManager.cmake`](../../cmake/deps-manager/DepsManager.cmake))
fetches it at configure, unless a local checkout stands at `deps/<name>`
(your symlinks), `DEPS_<NAME>_PATH` names one, or `DEPS_LOCAL_ROOT` holds
one. The release ships DepsManager as it is. Dependencies publish the same way, so a
release builds against their current public `main`.

## What is stripped

`release.toml`'s `[strip] paths`: the internal process documents, this
tool, and `release.toml` itself. Add a path there (a file, or a directory
ending in `/`) to keep it internal; `plan` reports a rule that matches
nothing.

Its tests:

```
uv run --project tools/release python -m unittest discover -s tools/release/tests
```
