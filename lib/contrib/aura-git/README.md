# aura-git

`git-status`, `git-diff`, `git-log`, `git-commit`, `git-branch-current`,
`git-stage`, and `git-rev-parse`, which left the standard library (#5709,
audit in `docs/stdlib/layering.md`): the surface follows git, not the Aura
release.

The backend is this package's native library, `native/git_ext.c`, an
`aura_ext` ABI 1 module over libgit2. aura builds it beside the binary as
`ext/libaura_git.so` (installed as `lib/aura/ext/libaura_git.so`) when it is
configured with `AURA_ENABLE_GIT=ON` (the default) and libgit2 is found.
`status`, `diff`, `log`, `commit`, and `stage` are `BLOCKING`, so on a
scheduler fiber they run on the offload pool.

Policy stays in aura. Every call first asks `(git-jail op ...)`: the effect
checks, the tenant exec fence, the tenant string checks, and the git-stage
path checks run there. Under a tenant exec jail (Restricted with several
tenants, or Strict) `git-jail` runs a jailed `git` child under the caller's
tenant root and returns its result; the in-process backend is not used, and
`(git-native ...)` refuses. Otherwise `git-jail` answers `'passthrough` and
the call goes to libgit2 in this process. With `AURA_ENABLE_GIT=OFF` neither
prim exists, so the require fails.

The package declares `exec`, `io-write`, and `network`. `git-jail` is
write|exec by name, and `(git-jail "commit" ...)` also takes `network`
because a commit hook may push (#2072). `io-read` was dropped: `read-file`
is the application's `has_capability` grant, and the effect table does not
emit it, so declaring it did not change admission. Until it has its own
repository it ships with aura under `lib/contrib/`, which is not on the std
search path.

```toml
[dependencies]
aura-git = { path = "<aura>/lib/contrib/aura-git" }
```

```lisp
(require "aura-git/git" all:)
(display (git-branch-current))
```

For one release `(require "std/git")` still loads the module from here and
prints one stderr warning that names this package.
