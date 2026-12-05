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
| `aura cache ls [--json] [--dry-run]` | list the package cache: name, version, hash, size, last use |
| `aura index update [--json] [--accept-keys] [--offline]` | fetch `config.json` into the index cache; package files are fetched on demand |
| `aura pkg audit` | capabilities each package declares and this application allows |

`--locked` means aura.lock must already match aura.toml; `--frozen` adds
`--offline`. `add`, `remove`, and `update` rewrite the lock, so they refuse
both flags and change nothing. `fetch --frozen` and `verify --locked` check
the lock first. `aura run` and `aura test` read the local directory or the
cached index only; they do not fetch it. When they write a missing or stale
lock they print a `note:` and a `hint:`, and with `--locked` they fail instead.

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

`AURA_PKG_INDEX` names the index. A directory is read in place. An `http(s)`
URL, or an unset variable, is the remote index. The default URL is
`https://github.com/cybrid-systems/aura-index`. The layout is
[index.md](index.md).

```
aura index update
aura index update --json
aura index update --accept-keys
aura add greeter --offline
```

`aura index update` fetches `config.json` into
`~/.aura/index/<sha256 of the source>/`. `aura add`, `aura update`, and
`aura fetch` also fetch the sparse package files they resolve. A `304`
response leaves the cached file untouched. A truncated body is discarded.
`config.json` `keys` are the trust root: when the cached keys change, the
client refuses and prints both fingerprints until
`aura index update --accept-keys`. `--offline` reads that cache only; a
missing cache fails and the error names `aura index update`. `git` and
`path` dependencies do not read the index. `AURA_PKG_MIRROR` rewrites
GitHub source, release, and index URLs onto a directory or an HTTP mirror.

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
runs read only `./vendor`, the package cache (`~/.aura/pkg/`), and the
index cache (`~/.aura/index/`). They do not fetch the index.

`aura add`, `aura remove`, `aura update`, and `aura vendor` take an
exclusive flock on `.aura/pkg.flock` in the project before they read or
write `aura.toml`, `aura.lock`, or `vendor/`. The wait is limited. If the
lock is still held, the command fails with `lock busy` and the holder pid
and does not overwrite either file. Temp files use a unique name opened
with `O_EXCL`. The lock disappears with the process, including after
`kill -9`.

## The package cache

Installed packages live in `~/.aura/pkg/<name>/<version>-<hash>/`. That
tree is read-only. Last use is the mtime of the sibling `<dir>.used`
file, written when a package is loaded from the cache, not inside the
tree. The full tree hash is the sibling `<dir>.hash`.

```
aura cache ls [--json] [--dry-run]
aura cache prune --tmp [--json] [--dry-run]
aura cache prune --older-than DAYS [--json] [--dry-run]
aura cache clean [--json] [--dry-run]
aura cache verify [--json] [--dry-run]
```

`prune --tmp` deletes `.tmp-*` install directories whose pid is gone or
whose directory is older than one hour, and leaves live entries alone.
`prune --older-than` deletes entries last used more than that many days
ago. `clean` restores write permission and deletes the whole cache;
`aura fetch` fills it again. `verify` recomputes each tree hash and
reports a tampered directory. It does not delete it. `--dry-run` prints
what prune and clean would remove.

In CI, persist `~/.aura/pkg` between jobs and leave `.tmp-*` out of that
cache. Run `aura cache prune --tmp` at the start of the job and
`aura cache verify` before trusting the restored tree. If verify fails,
`aura cache clean` and fetch again.

## How sources are fetched

Tree hashes check what arrives; these limits bound how it is fetched.
Transitive git URLs come from downloaded manifests and are untrusted.

| Rule | Default | Change with |
|---|---|---|
| git URLs: `https://`, `ssh://`, `git@host:path`, `file://`, absolute path; never a leading `-` | `git://`, `http://` refused | `AURA_PKG_ALLOW_INSECURE=1` |
| curl downloads: https only, also across redirects | on | `AURA_PKG_ALLOW_INSECURE=1` |
| Total time per git/curl/tar process (then its process group is killed) | 120 s | `AURA_PKG_TIMEOUT=<seconds>` |
| Bytes per download and per fetched package | 256 MiB | `AURA_PKG_MAX_BYTES=<bytes>` |
| Files per fetched package | 20000 | `AURA_PKG_MAX_FILES=<n>` |

Source tarballs are listed before extraction: only regular files and
directories with relative, `..`-free names pass, and the listing must fit
the limits above. Nothing is written when the listing fails. Extraction
ignores archive owners and modes. A plain-http `AURA_PKG_MIRROR` also needs
`AURA_PKG_ALLOW_INSECURE=1`; directory and `file://` mirrors do not.
Child output is captured in a private `mkdtemp` directory, never in a
predictable `/tmp` name.

## External tools

The runtime uses only the C++ standard library; fetching hands off to these
programs. `aura pkg doctor [--json]` checks each one, the `AURA_PKG_*`
settings and the cache, and lists what the current project still needs.
It installs nothing.

| Tool | Used for | Needed by |
|---|---|---|
| `git` | clone git sources; `aura publish` reads the project checkout | `aura fetch` / `run` of a git package not yet in the cache; `aura publish` |
| `curl` | download https archives and native artifacts | an https package whose git fetch failed; a remote native artifact |
| `tar` | list and unpack source tarballs | a tarball source, the https archive fallback |
| `zstd` | `tar --zstd` for `.tar.zst` source tarballs | `.tar.zst` sources only |
| `libzstd.so.1` (dlopen) | unpack native artifacts (`AURA_PKG_LIBZSTD=<absolute path>` names another file) | packages with a native artifact for this target |
| `cc` | compile `native/ext.c` | `aura pkg build` only |

Nothing is needed for path dependencies, `./vendor`, packages already in
the cache, `--frozen`, or `AURA_PKG_OFFLINE=1`. A missing program is
reported by name (``required program `git` not found on PATH``, with a
pointer to `aura pkg doctor`), never as a generic fetch failure.

`aura pkg doctor --json` prints one object:

| Field | Meaning |
|---|---|
| `ok` | no check has status `fail`; the exit code is 0 exactly when true |
| `project` | project root, or `null` outside a project |
| `checks[]` | `name` (`tool:git`, `tool:curl`, `tool:tar`, `tool:zstd`, `lib:libzstd`, `env:AURA_PKG_INDEX`, `env:AURA_PKG_MIRROR`, `env:AURA_PKG_OFFLINE`, `cache`, `project`), `status` (`ok`/`warn`/`fail`), `detail`, `hint` |
| `needs[]` | `tool`, `package`, `why`, `fallback` (only on the https archive path) |
| `summary` | `no external tools needed`, the no-lock or no-project note, or empty when `needs` lists something |

A tool the project needs that is missing is `fail`; one it does not need is
`warn`.

## What a package may do

`aura pkg audit` lists each dependency, the capabilities it declares, and
the ones this application allows. A package runs with the intersection of
the application's grant and its own declaration. Native code needs
`[allow-native] <name> = true` and is fully trusted
(see [native.md](native.md)).

The standard library and package split is in
[docs/stdlib/layering.md](../stdlib/layering.md).

## Packages are frozen; upgrades are trials

Evolution (`mutate:*`, `evo:trial`, hot strategies) changes the
application, not its packages. `mutate:rebind` of a name whose procedure a
package defined is refused with a `frozen-package` error that names the
package. Wrap the export in an application define, or define the same name
in the application, and evolve that. The cache is read-only and every load
checks the tree hash in `aura.lock`.

Upgrading a package is a gated evolution:

```
cp -r app /tmp/app-up && (cd /tmp/app-up && aura update)
aura evo pkg-trial /tmp/app-up/aura.lock --runs 3      # in app/
aura evo pkg-rollback                                  # back to the previous lock
```

`pkg-trial NEW.lock` takes the `aura.toml` beside `NEW.lock` (or
`--manifest FILE`), since a lock only matches its own manifest. It runs the
replay set, `aura test --locked` and, with `--bus FILE`, `aura bus-repro
FILE`, `--runs` times in child processes, first under the current lock and
then with the new files installed. The new lock stays only when every
baseline and every candidate run passes. Otherwise both files go back to
their previous bytes. Each decision is one evo log record of kind
`pkg-trial` (`aura evo log`) whose evidence holds `old_lock` and `new_lock`
(`sha256:` of the lock files). Every lock and its manifest are kept under
`.aura/evo/locks/<sha256>.lock` and `.toml`, so `aura evo pkg-rollback
[SHA256]` switches back without fetching anything. A process that already
loaded the package keeps the old code until it restarts or reloads the
module. A vendored project (`vendor/MANIFEST`) is refused: vendor pins take
precedence over `aura.lock`. A package with a native extension is loaded
only in the child processes, so a crashing upgrade cannot take down the
caller.
