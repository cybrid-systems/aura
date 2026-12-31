# Getting started: projects and capabilities (#4912, #4913)

## The first run

    aura demo

prints the signature record: a definition is written into the live AST, kept
or rolled back, and the live source after each decision.

    1 ROLLBACK  (define (guess) 10)   live (define (guess) 0)
    2 KEEP      (define (guess) 7)    live (define (guess) 7)
    3 ROLLBACK  (define (guess) 2)    live (define (guess) 7)
    4 KEEP      (define (guess) 42)   live (define (guess) 42)
    (guess) => 42

`aura demo agent` prints the two-role dialogue. The same evolve program is a
project you can edit:

    aura new evolve demo      # or: app (modules + tests), evolve-moo
                              # (multi-objective + QD), agent (two roles)
    cd demo
    aura run

`aura new` writes `aura.toml`, the program, `tests/` with golden files, a
`.github/workflows/ci.yml` and a README. In a project:

| command | what it does |
|---|---|
| `aura run [entry.aura]` | runs `entry` from `aura.toml` (default `main.aura`) with the project root as cwd and the project's `preset` |
| `aura test` | runs every `tests/*.aura` with the project's `preset` and compares stdout with the `.golden` beside it; `--update` rewrites the goldens |
| `(require "lib/x")` | resolves from the project root; `"./x"` stays relative to the requiring file |

`aura.toml` keys the runner uses for the program itself: `entry`, `preset`,
`out`. Its `[dependencies]` table records `aura = "<channel>"`: the aura
release the project was made with (`nightly` from a nightly or local build,
`X.Y.Z` from a release). The generated CI runs
`ghcr.io/cybrid-systems/aura:<channel>`, so it works before any stable
release exists; bump both lines together to move the project to a release.
Modules are files in the project (`require` resolves from the root) and `std/*`
ships with aura. Packages: [using them](pkg/guide.md) and
[writing one](pkg/authoring.md) (`aura new package <dir>`).

`aura run` and `aura test` also check the rest of the file. A dependency other
than the `aura` pin is an inline table: `git` plus a version constraint
(`^`, `~`, `=`, or `>=`), a `path` for a local checkout, or a `version` alone.
Those lines are recorded and are not fetched. When `AURA_PKG_CATALOG` points
at a local directory of published tags, `aura run` and `aura test` select
dependencies by minimal version selection: the highest lower bound allowed
by every constraint, then the lowest published tag still inside the range.
One package name keeps one major version. The selection is written to
`aura.lock` with the tag commit, a canonical tar hash of the source tree
(paths sorted, mode normalized, mtime stripped), and any artifact hash. A
moved tag or a hash mismatch is an error and prints the expected and actual
values; the lock is not rewritten to follow a moved tag. Resolving against
the catalog does not open a network connection. `--locked` fails when the
lock disagrees with the manifest. `--frozen` does not write a lock.

`AURA_PKG_INDEX` is a local directory or an `http(s)` URL of index files
(`docs/pkg/index.md`). Unset, it is `https://github.com/cybrid-systems/aura-index`,
cached by `aura index update`. A dependency written as
`name = { version = "^0.1" }` is selected from that index by the same minimal
version selection and recorded in `aura.lock`. `aura publish` prints one line
for the package in the working tree and opens the index pull request with
your own `GITHUB_TOKEN` or `gh` login; without credentials it prints the
manual steps, and `--index` appends the line to a local checkout.

`aura pkg build` compiles `native/ext.c` into
`<name>-<version>-<target>.tar.zst` for `linux-x86_64-gnu` or
`linux-arm64-gnu` and records that product in `aura.lock.local`. It does not
change `aura.lock` and it does not upload a release. The client checks an
ed25519 signature over the artifact's SHA-256 before it loads the shared
object. An unsigned community archive is refused unless `[allow-native]`
names that package. See `docs/pkg/native.md`.

A locked git package is fetched when a program requires it, or by
`aura vendor`. The fetch is a shallow `git` clone of the locked tag, checked
against the lock's commit and tree hash, then stored read-only under
`~/.aura/pkg/<name>/<version>-<hash>/`. `AURA_PKG_MIRROR` rewrites GitHub
source and release URLs onto a directory or an HTTP GET mirror. `./vendor`
is preferred when `vendor/MANIFEST` is present. `AURA_PKG_OFFLINE=1` and
`--frozen` read only that directory and the cache. `(require "pkg/mod")`
loads from the package. `std/` is always the standard library that ships
with aura, even when a package contains a file of the same name.
`[package]`, `[native]`, and `[allow-native]` describe a package. An unknown field or table is an error
at `aura.toml:line`. An application `name` is a free string. A package name
is lowercase letters, digits, and hyphens; the `aura-` prefix is reserved
for the official packages named by the index `config.json` `packages` field
when that field is present, and otherwise for the list compiled into the client.

## Capability presets

The default sandbox is Restricted: a program can read, but it cannot rewrite
its live AST (`mutate`) or write files. Pick a preset instead of turning the
sandbox off:

| scenario | run with |
|---|---|
| a self-evolving program on your machine (`set-code`, `mutate:rebind`, `ast:restore`, `write-file`) | `--preset dev` |
| the same program in CI | `--preset ci` (like dev, but files may be written only under `out/`) |
| a service / untrusted code | `--preset prod` (the Restricted default) |
| hot-swap one define in production | `--preset prod --grant mutate:rebind` |
| that service, also listening | `--preset prod --grant mutate:rebind,network` |
| only one outbound host | `--preset prod --grant mutate:rebind,network:api.example.com` |
| that service, also loading a native library | `--preset prod --grant mutate:rebind,network,ffi:libplugin.so` |
| run only one command | `--grant exec:git` or `--grant shell:make` |
| read only under some directories | `--grant read:data/` (prod default is project/entry/tenant root) |
| only one extra capability | `--grant write` (or `mutate`, `ffi`, `exec`, `network`) |
| write only under some directories | `--grant write:out/` (repeatable: `--grant write:out/,write:data/`) |
| dev minus something | `--preset dev --deny write` |

The preset can also come from `AURA_PRESET=dev` or `preset = "dev"` in
`aura.toml` (the flag wins, then the env var, then the file). `aura test`
resolves it the same way and passes it to every test it runs, so a test sees
the project preset without repeating the flag. Every run with a preset prints
one line naming the effective capabilities, for example

    aura: preset=dev sandbox=restricted caps=mutate,read,write (tenant=0, ws=0)

With `--preset ci` or `--grant write:DIR/`, `write-file`, `make-directory`,
`file-copy` (destination), `file-delete`, `serialize-workspace` and
`generate-type-sigs` must stay under the listed directories (for `ci`: the
`out` key of `aura.toml`, default `out/`, relative to the directory the run
starts in; `aura run` starts in the project root). The path is resolved first,
so `out/../x` and a symlink inside `out/` that points elsewhere are refused:

    effect-denied: write-path not granted for x.txt (writable: out/) op=write-file

and the banner shows the scope, e.g. `caps=mutate,read,write:out/`. A bare
`--grant write` (or `--preset dev`) lifts the scope.

`--preset prod` still rejects broad `write`, `mutate` (other than
`mutate:rebind`), and broad `exec`. It accepts `mutate:rebind`,
`network`/`net` or scoped `network:HOST` / `net:CIDR`, `ffi` or
`ffi:LIB`, `read:DIR/`, and host-scoped `exec:CMD` / `shell:CMD`.
`mutate:rebind` admits only `(mutate :rebind ...)`. It does not admit
`set-code`, any other `mutate:*` operation, or a file write. The call still
passes the mutation boundary, the type gate, and the effect audit; an allow
is recorded with reason `mutate:rebind`. Scoped network/exec/ffi grants
deny targets outside the listed hosts/CIDRs, commands, or libraries;
outbound `tcp-connect`/`http-request` and `shell`/`command-output` enforce
them before the host call. Native loads record the agent, library name, and
that native code runs outside the Aura sandbox. The banner names the narrow
grant, for example `caps=read,ffi`,
`caps=read,network,mutate:rebind`, or
`caps=read,ffi,network,mutate:rebind`.

Prod and default Restricted reads stay inside the project root, the entry
file's directory, and `AURA_TENANT_FS_ROOT`; `--grant read:DIR/` adds an
explicit root. `read-file`, `load`, `file-exists?`, `directory-list`,
`file-size`, and `file-copy` (source) refuse `..` and symlink escapes with
`effect-denied: read-path not granted for PATH (readable: ...) op=...`.
Secret store files are never readable by an agent through `read-file` or
`secret-read`; `secret:use-raw` is denied under an agent layer. Under an
agent, `std/secret` `secret:use` passes a scoped opaque handle (never raw
plaintext) that trusted native transports (`http-request`, `http-post`)
resolve on the wire and revokes it when the callback returns.

`mutate:rebind` replaces a live workspace define by name. A name that is
not in the workspace is **added**: a new top-level define is linked in and
the call returns `#t`, the same as a successful replace. It does not mean
"not found". Defines that arrived only from a file, `-e`, or `--load` are
not in the live AST until `(set-code ...)` and `(eval-current)`; rebind
then returns `no-workspace` rather than a usage error.

`--quiet` drops it. `macro-self-evo`, `tenant-admin` and `syscall` are never
granted from the command line; they remain host-side grants (#4575).
`--preset prod` and the default Restricted mode (no `--preset`, including
`--load`) ignore `AURA_SANDBOX=off` and keep sandbox checks enabled (the
startup banner says so). `--preset dev` keeps the off hatch for local
debugging only. `--preset prod` rejects wildcard `exec:*` / `shell:*`,
scoped `exec:CMD` rejects shell metacharacters and matches exact `argv[0]`,
and `ffi:LIB` matches exact normalized path or basename.

### Agent security (v0.3.18)

Agent fibers spawned by `orch:spawn-agent` (and the `std/agent` closed loop)
carry a tenant-scoped agent principal. The effective capability is process ∩
tenant ∩ agent; an agent layer can only narrow (omit it and the existing
tenant behavior is unchanged). `:grant` narrows the spawned agent, and
`agent:delegate!` intersects with the parent's current effective grants; it
also accepts an optional deadline (`ttl-ms`) and `:max-uses`, and
`agent:revoke!` / `agent:revoke-delegation!` blocks subsequent operations
and cascades to all child/descendant delegations. Started atomic batches
re-check the delegation chain before commit.

Use `--preset dev` for local agent development and `--preset prod` with a
narrow grant for production (`mutate:rebind` for hot-swap, `network:HOST` /
`exec:CMD` for tools, `ffi:LIB` for native code). `agent:propose` produces a
pending operation list without touching the live workspace; `agent:apply`
(and direct mutation calls) go through the same per-operation authorization
as a direct call, so a proposal-only agent cannot commit. High-risk production
operations (`mutate:set-body`, `mutate:restore` including inside
`mutate:atomic-batch`, native `c-load`/`ext:load`, and widening an
existing agent's grant via `agent:grant!`) require a single-use approval
record (or explicit `max-uses`) bound to operation, target, and agent
(`approval:grant!`, `approval:revoke!`); the proposing agent cannot
approve its own change and an approval never widens the capability grant. Shadow trials use
`mutate :overlay-begin` / `:overlay-set!` / `:overlay-rollback`, which keep
live values unchanged and isolate concurrent trials. Per-agent mutation
budgets use `:budget N` on `orch:spawn-agent` and return a structured
`agent-budget-exceeded` refusal without committing a partial batch. Agent
and round provenance is carried on mutation-log and evolution records
(`agent`, `parent-agent`, `round`, `change_id`); `evo:trace` filters by
`agent`, `round`, and `outcome`. `AURA_SANDBOX=off` is not accepted as a
production escape hatch.

## Runtime knobs

Every `AURA_*` runtime knob is declared once in `src/core/runtime_config_table.inc`
(name, type, default, doc) and parsed into one typed snapshot at startup; modules
read that snapshot instead of calling `getenv` at their own sites. `aura config`
prints the same table with the value in effect for the process:

    aura config            # name, type, set?, value (and doc via --json)
    aura config --set      # only knobs present in the environment
    aura config --json     # one JSON object per knob, including its doc

Unset still means the built-in default: the table never makes a knob mandatory.

`AURA_MOD_TIMING=1` prints the exclusive and inclusive phase split of every
module load (read, parse, expand, eval/eval_incl, eval_self, nested, depth,
cache, seal, ir, publish), every require injection (with caller and prefix
mode), and a process-wide `[boot-timeline]` summary on stderr:

    [mod-timing] /path/to/lib.aura read=30us parse=1318us expand=11us \
        eval=5568us eval_incl=5568us eval_self=1200us nested=1 depth=0 \
        cache=hit seal=176us ir=620us publish=288us total=8012us
    [inj-timing] lib/a binds=4009 inject=2000us caller=<entry> mode=all
    [boot-timeline] phase=exit total_wall=...

Set `AURA_MOD_TIMING_JSON=1` for machine-readable JSON lines.

A top-level `require` is hoisted before the first form of the program, so
an in-program clock (`monotonic-ms`) can never see its cost — the report
is where that time shows up.

### Module disk cache (#5374)

Every `require` lowers its module's function defines to IR and stores the
bundles in a content-keyed disk cache:
`$XDG_CACHE_HOME/aura/modules/<path>_<content-hash>_<build-sha>.abfc`
(or `~/.cache/aura/modules/` when `XDG_CACHE_HOME` is unset). The next
process that requires the same content reads the bundles back and skips
the lowering; the module body itself is still evaluated (exports must be
registered in the live environment). Changing the file's content — or
running a different build — produces a different key, so a stale bundle
is never loaded. The cache directory is created `0700` and cache files
`0600`; a shared or foreign-owned directory is refused, not written.
With both `XDG_CACHE_HOME` and `HOME` unset the cache is simply off.
`AURA_MOD_TIMING=1` shows the effect as a smaller `ir=` phase on the
second load.
