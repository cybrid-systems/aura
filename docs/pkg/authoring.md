# Writing a package

```
aura new package greeter        # or: aura new --template package greeter
cd greeter && aura test
```

The template is a git-ready package: `aura.toml` with `[package]`, one
module (`greet.aura`, required as `greeter/greet` by users and by the
package's own modules and tests), a golden test,
and `.github/workflows/ci.yml`. For a package with C code use
`aura new native-package <dir>` (see [native.md](native.md)).

## The manifest

```toml
name = "greeter"          # the project itself (aura run / aura test)
entry = "main.aura"

[package]
name = "greeter"
version = "0.1.0"
aura = ">=0.3.9"          # optional: the aura versions it supports
license = "Apache-2.0"
capabilities = []         # network, io-read, io-write, exec, ffi, mutate, self-evo
exports = ["greeter/greet"]
```

A package name is lowercase letters, digits, and single hyphens. `aura-` is
reserved for official packages. Modules live at the package root, so
`greeter/greet` is `greet.aura`. Dependencies of the package go in its own
`[dependencies]`; `{ version = ... }` lines become the index line's `deps`.

`capabilities` is a promise checked at run time: an effect that is not
declared is denied with the package's name, even when the application grants
it ([capabilities.md](capabilities.md)). Declare only what the code uses.

## Versions and tags

Versions are `X.Y.Z`. A release is the git tag `vX.Y.Z` on the commit whose
`[package] version` is `X.Y.Z`. A published version never changes: to fix
it, publish the next version. Breaking changes raise the major version
(the minor version before 1.0).

## Publishing

1. Commit, tag `v0.1.0`, push the tag. The worktree must be clean.
2. `aura publish --dry-run` checks the same rules and prints the index line:
   name, version, the `origin` URL, commit, tree hash, deps, `aura`, and
   capabilities. It also runs `aura pkg lint` and refuses a capability the
   package uses but does not declare. Full usage:
   `aura publish [--dry-run] [--index DIR] [--sig HEX]`.
3. Add the line to the index. `aura publish --index <index checkout>` appends
   it at the right path; publishing the same commit again changes nothing,
   and a different body for the same version is an error.
4. Open a pull request on the index repository with that line as the body.
   Its CI runs `tools/pkg/check_index.py <index> --base <previous>`, which
   clones the tag, checks the tree hash, the schema, the path, the
   dependencies, and signatures.

`aura publish` never opens the pull request itself.

## Yanking

To yank, change `"yanked":false` to `"yanked":true` on that version's line
in a pull request. Nothing else on the line may change, and the checker's
`--base` mode enforces that. Existing `aura.lock` files keep working; new
resolutions skip the version. `aura verify` and `aura pkg audit` print the
yanked name, version, and `aura update <pkg>`; `--deny-yanked` makes that
check fail. `aura run` and `aura test` print one `note:` when the index is
already local and do not fetch it.
