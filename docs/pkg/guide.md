# Using packages

A dependency is one line in `[dependencies]` of the project's `aura.toml`.
`aura add` writes that line, resolves `aura.lock`, and fetches the package;
editing the line by hand and running `aura run` or `aura test` does the same.

```
aura add greeter                        # newest published, written as ^X.Y.Z
aura add greeter@^0.1                   # an explicit constraint
aura add aura-pg@^0.1 --git https://github.com/cybrid-systems/aura-pg
aura add mylib --path ../mylib          # a local checkout
```

```toml
[dependencies]
aura = "0.3.9"                                    # the aura release pin
greeter = { version = "^0.1" }                    # from the index
aura-pg = { git = "https://github.com/cybrid-systems/aura-pg", version = "^0.1" }
mylib = { path = "../mylib" }                     # a local checkout
```

Modules of a package are required by package name: `(require "greeter/greet")`
loads `greet.aura` from the package root. `std/` is always the standard
library that ships with aura.

## Commands

Each command takes `--json` (one JSON object on stdout, for agents) and,
except `verify`, `--offline` (vendor and cache only, same as
`AURA_PKG_OFFLINE=1`). A failed `add`, `remove`, or `update` leaves both
`aura.toml` and `aura.lock` as they were.

| Usage | Does |
|---|---|
| `aura add <name>[@<req>] [--git URL] [--path DIR] [--locked] [--frozen] [--offline] [--json]` | add or replace the dependency line, resolve, fetch |
| `aura remove <name> [--locked] [--frozen] [--offline] [--json]` | drop the line and re-resolve |
| `aura update [<name>] [--locked] [--frozen] [--offline] [--json]` | raise constraints to the newest release they allow, print `old -> new` |
| `aura fetch [--locked] [--frozen] [--offline] [--json]` | put every locked package in the cache |
| `aura verify [--locked] [--frozen] [--offline] [--json]` | re-hash vendor, path, and cache copies and native artifacts against the lock |
| `aura vendor [--frozen]` | copy every locked package into `./vendor` |
| `aura pkg audit` | capabilities each package declares and this application allows |

`--locked` means aura.lock must already match aura.toml; `--frozen` adds
`--offline`. `add`, `remove`, and `update` rewrite the lock, so they refuse
both flags and change nothing. `fetch --frozen` and `verify --locked` check
the lock first. `aura run` and `aura test` resolve from the local index only;
when they write a missing or stale lock they print a `note:` and a `hint:`,
and with `--locked` they fail instead.

## Versions

Constraints are `^`, `~`, `=`, and `>=`. Selection is minimal: the highest
lower bound that every constraint allows, then the lowest published version
still in range. Yanked versions are not selected. One package name keeps one
major version in a project.

`aura update` keeps selection deterministic by writing the newer floor into
`aura.toml` (`^0.1` becomes `^0.1.4`); the lock follows. A move to a new
major (`^0.1` to `^0.2`) is an explicit `aura add greeter@^0.2`. `=X.Y.Z`
pins and path dependencies are not updated. `aura run --locked` fails when
the lock no longer matches the manifest; use it in CI.

## The index and mirrors

`AURA_PKG_INDEX` names the index: a local directory or checkout with the
layout in [index.md](index.md). `{ version = ... }` dependencies are read from
it; `git` and `path` dependencies are not. `AURA_PKG_MIRROR` rewrites GitHub
source and release URLs onto a directory or an HTTP mirror.

## aura.lock

`aura.lock` is written by `aura run` and `aura test`; commit it. One
`[[package]]` table per dependency, in dependency order:

```toml
[[package]]
name = "greeter"
version = "0.1.0"
source = "git+file:///srv/greeter"
commit = "<40 hex>"
tree-hash = "sha256:<64 hex>"
capabilities = []
```

`source` is `git+URL` or `path+DIR`. `commit` and `tree-hash` pin the exact
source: a moved tag or a different tree is an error that prints both values,
and the lock is not rewritten to follow it. `capabilities` is what the
package declares (see [capabilities.md](capabilities.md)). A native artifact
adds its sha256. `aura.lock.local` is a per-checkout override written by
`aura pkg build`; do not commit it.

## Vendor and offline

```
aura vendor            # copy every locked package into ./vendor
AURA_PKG_OFFLINE=1 aura run
aura run --frozen      # no lock write, no network
aura verify            # every copy still matches aura.lock
```

`./vendor` is preferred when `vendor/MANIFEST` exists. Offline and frozen
runs read only `./vendor` and the cache (`~/.aura/pkg/`).

## What a package may do

`aura pkg audit` lists each dependency, the capabilities it declares, and
the ones this application allows. A package runs with the intersection of
the application's grant and its own declaration. Native code needs
`[allow-native] <name> = true` and is fully trusted
(see [native.md](native.md)).

The standard library and package split is in
[docs/stdlib/layering.md](../stdlib/layering.md).
