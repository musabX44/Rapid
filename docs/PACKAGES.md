# Rapid: package manager (`rapid`)

A **git-based** package manager **written in the Rapid language** in
`tools/rapid/rapid.rapid`. Compiled binary: `tools/rapid/rapid` (Linux) or
`tools/rapid/rapid.exe` (Windows). Command: `./rapid` (Linux) or `tools/rapid/rapid.exe` (Windows)
(Windows). Build with: `make rapid` (Linux) or `make -f Makefile.win rapid`
(Windows).

## Commands

- `rapid init [name]` — creates `rapid.toml` + `src/main.rapid`.
- `rapid install` — installs the dependencies from `rapid.toml` into
  `rapid_modules/` (git clone or local copy). Commit SHAs are written to
  `rapid.lock`.
- `rapid add <name> <url|path>` — adds a dependency and installs it.
- `rapid remove <name>` — removes the dependency from the manifest and
  `rapid_modules/`.
- `rapid update [name]` — updates dependencies (`git pull`).
- `rapid build [--release]` — compiles with rapidc.
- `rapid run [--release]` — compiles and runs.
- `rapid clean` — cleans `build/`.
- `rapid list` — lists dependencies.

## Manifest (rapid.toml)

```toml
[package]
name = "myapp"
version = "0.1.0"
main = "src/main.rapid"

[dependencies]
foo = "https://github.com/user/foo.git"
bar = { path = "../bar" }
baz = { git = "https://github.com/user/baz.git", tag = "v1.0" }
```

## Git-based resolution

- If a dependency is a git URL (`http(s)://`, `git@`, `file://`), it is
  fetched with `git clone --depth 1`. If `branch`/`tag`/`commit`/`rev` is
  given, that ref is checked out.
- If it is a local path (`path = "..."`), the directory is copied (`cp -r`).
- Installed commit SHAs are stored in `rapid.lock` as `name <sha> <spec>`
  (for reproducible installs).

## Limits

- No version ranges (semver); always the latest `main` (or the specified ref)
  is cloned.
- No build cache; every `build` is a full compile.
- `use` integration is manual: the package path must be `use`d as
  `rapid_modules/<name>/...`.
- No registry (central package store); only git URL / local path.
- An MSYS2/bash environment is assumed (on Windows, `bash` must be on PATH).