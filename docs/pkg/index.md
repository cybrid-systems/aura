# Package index

The index is a git repository of static files. Clients download files. There
is no search site and no registry API. The default repository is
`https://github.com/cybrid-systems/aura-index`. This document is the format.

`AURA_PKG_INDEX` selects the source. A directory is read in place. An
`http(s)` URL is fetched. When the variable is unset, the client uses the
default URL above. `aura index update` stores the remote files under
`~/.aura/index/<sha256 of the configured source>/`. The hash is of that
source string, not of a mirror-rewritten URL. `aura add`, `aura update`, and
`aura fetch` download `config.json` and the sparse files for the packages
they resolve. `aura run` and `aura test` read the directory or the cache
and do not open a connection. `--offline` does the same; a missing cache
fails with `hint: aura index update`.

Each GET sends `If-None-Match` when the cache has an ETag. A `304` leaves
the cached bytes in place. The client writes a temp file and renames it
over the cache only after the body parses. A truncated or corrupt body is
deleted and the previous file stays. `config.json` `keys` are the trust
root. If a later `config.json` has a different key set, the client prints
the old and new fingerprints and keeps the cached file until
`aura index update --accept-keys`.

A GitHub repository URL (`https://github.com/<owner>/<repo>`, optional
`.git` or trailing slash, no extra path) is fetched as
`https://github.com/<owner>/<repo>/raw/HEAD/<sparse-path>`. Any other
`http(s)` base is `<base>/<sparse-path>`. `AURA_PKG_MIRROR` rewrites a
`github.com` URL the same way it rewrites other GitHub URLs. Git
dependencies do not read the index. A dependency written as
`name = { version = "^0.1" }` does.

A mirror is a directory with the same layout, or a static HTTP server of
those files.

## Layout

```
config.json
au/ra/aura-pg
```

`config.json` is one JSON object:

```json
{"version":1,"dl-mirror":[],"keys":["ed25519:<64 lowercase hex>"],"packages":["aura-pg"]}
```

`version` is `1`. `dl-mirror` is a list of mirror roots. `keys` lists the
official ed25519 public keys. A name that starts with `aura-` must verify
under one of those keys. The name `aura` is not a package.

`packages` is optional. When it is present it is the official-name allowlist
and it replaces the list compiled into the client. An empty array means no
`aura-` name is official. When the field is absent, the compiled list is
used and no warning is printed. When the two sets differ, the client prints
both sorted lists once and the index list wins.

Package files have no extension. The path is the crates.io sparse rule,
which is what "first two characters / third and fourth / full name" means
for a name of four or more characters. `aura-pg` is `au/ra/aura-pg` (the
third and fourth characters are `ra`, not a separate `ag` prefix).

| Name length | Path |
|---|---|
| 1 | `1/{name}` |
| 2 | `2/{name}` |
| 3 | `3/{name[0]}/{name}` |
| 4 or more | `{name[0:2]}/{name[2:4]}/{name}` |

Every package file is in a subdirectory, so the client and the checker
ignore plain files at the root other than `config.json` (an index checkout
keeps `README.md`, `LICENSE`, and `CONTRIBUTING.md` there). Dot entries
and `schema/` are skipped too; any other file below the root must be a
package file.

Each file is NDJSON: one JSON object per line, one version per line. Lines
are appended. A published version is not rewritten. Yanking sets `yanked` to
`true` on that line and changes nothing else. Unknown fields are errors.

```json
{"name":"aura-pg","vers":"0.1.3","git":"https://github.com/cybrid-systems/aura-pg","commit":"<40 hex>","tree":"sha256:<64 hex>","deps":[{"name":"aura-tls","req":"^0.1","optional":true}],"aura":">=0.3.9","caps":["network"],"native":[{"target":"linux-x86_64-gnu","url":"https://example/aura-pg.tar.zst","sha256":"<64 hex>"}],"sig":"ed25519:<128 hex>","yanked":false}
```

Required fields are `name`, `vers` (`X.Y.Z`, no `v`), `git` (a URL), `commit`,
`tree` (the canonical tree hash from `src/compiler/package_tree.hh`), and
`yanked`. `deps[].req` uses the same constraints as `aura.toml` (`^`, `~`,
`=`, `>=`). An optional dependency may be absent. A required dependency must
have a non-yanked version in the index that satisfies `req`.

`caps` is a subset of `network`, `io-read`, `io-write`, `exec`, `ffi`,
`mutate`, `self-evo`. A native object may add optional `sig` and `key`
together, an ed25519 signature over the raw SHA-256 of the artifact bytes,
separate from this index line.

Names are lowercase letters, digits, and hyphens, with no leading, trailing,
or doubled hyphen.

## Signature

`sig` is optional for any other name. When it is present it must verify.
The signed message is the raw SHA-256 digest (32 bytes) of the UTF-8
canonical JSON of the object with `sig` removed. Canonical JSON sorts object
keys, keeps array order, and uses no insignificant whitespace (`json.dumps`
with `sort_keys=True` and `separators=(",", ":")`). The signature is ed25519
over that digest. Official keys live in `config.json`. A key that is not
listed there cannot authorize an `aura-` name.

## Publish

`aura publish` prints one line for the package in the working tree. The tag
`vX.Y.Z` must be the current commit and the worktree must be clean. The line's
`git` URL is `origin` when that remote exists, otherwise `file://` plus the
package root. `aura publish --index <checkout>` appends the line at the
sparse path. Publishing the same commit and tree again does nothing. A
different body for that version is an error. Without `--index` or
`--dry-run`, `aura publish` opens the pull request with the publisher's own
credentials (see [authoring.md](authoring.md#publishing)).

## Check

`tools/pkg/check_index.py <index> [--base <previous>]` is the reference
checker an index repository runs in CI. It rejects a bad schema, a file at
the wrong path, a tampered tree hash (it clones the tag and hashes the
tree), a rewritten version, an `aura-` name without an official signature, a
signature that does not verify, a missing required dependency, a native
artifact whose sha256 does not match, and a native signature that does not
verify. `--base` allows `yanked` to change and
rejects every other change to a version that was already published. Artifact
URLs in the checker are `file://` paths or `http(s)` GET.
