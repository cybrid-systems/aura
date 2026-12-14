# Machine-readable diagnostics (#5240)

One diagnostic schema serves every face: a one-shot file/CLI run
(`--error-format=json`), `--serve`, `--serve-async`, the in-process
`aura::eval` ABI, and the language server. The human text stays the
default; it is rendered from the same structured `aura::diag::Diagnostic`
the JSON is built from.

## The object

One JSON object per line (NDJSON) on stderr, in stream order. A file run
reports the first error only (#4909).

```json
{"code":"UnboundVariable","severity":"error","file":"main.aura","span":{"start":{"line":3,"column":11},"end":{"line":3,"column":11}},"message":"memq","hint":"did you mean 'member'?","snippet":"  (memq x xs)"}
```

| Field | Type | Meaning |
| --- | --- | --- |
| `code` | string | Stable identity from `kind_ident()` (`src/reflect/diag_error_kind_names.hh`), e.g. `ParseError`, `TypeError`, `EffectDenied`. Never an enum ordinal: the enum may be reordered, this string may not change. |
| `severity` | string | `"error"` today. |
| `file` | string | Source path, omitted when the diagnostic has no file. |
| `span` | object | `{start,end}`, each `{line,column}`. **Lines and columns are 1-based. Columns are UTF-8 byte offsets in the line.** `end` equals `start` until the AST records an end. |
| `message` | string | The producer's message without the `kind: ` prefix or location. |
| `hint` | string, optional | The suggestion ("did you mean ...?"), also shown after the human text. |
| `notes` | array of strings, optional | Context frames (`Diagnostic::context_stack`). |
| `snippet` | string, optional | The source line the span points at. |

The column unit is part of the contract: a consumer that needs UTF-16
(LSP) converts from UTF-8 bytes, and a consumer that needs 0-based
coordinates subtracts one. `diag_json_format.py` pins both the byte
column (multi-byte literals before the error) and the 1-based line.

## Faces

Every face carries `code`, `message`, `span`, `hint` and `notes` with
the same values for the same program. Shell fields differ:

| Face | How | Shell fields |
| --- | --- | --- |
| file / `-e` | `aura --error-format=json file.aura` (`--error-format json` also works) | none; the object is the whole line |
| `--serve` | one JSON reply per request | `status:"error"`, `kind` (the same stable ident as `code`), `msg` (the human line) |
| `--serve-async` | one status line per request | `session`, `status:"error"`, `msg`, `display` |
| `aura::eval` | JSON record through `char**` | `status:"error"`, `kind` (display name), `line`/`column` (kept for older hosts) |
| `aura lsp` | `textDocument/publishDiagnostics` | `range`, `severity`, `source`, `code` (the ident); `message` still carries the human head and the hint (#5262 moves it to `relatedInformation`) |

The serve line protocol framing (#5158) and the daemon's exit code (always
0; errors live in the reply) are unchanged. Serve used to print an enum
ordinal in `kind` and a meaningless `node_id:4294967295`; both are gone.

## Exit codes (one-shot runs)

`aura file.aura`, `aura -e EXPR` and the tool positionals that read a
program use this table (also printed by `aura help`):

| Code | Phase | Examples |
| --- | --- | --- |
| 0 | success | the program ran and produced no error |
| 1 | runtime / unclassified | `(car 5)`, a division by zero today, an uncaught exception |
| 2 | usage | no program, unknown option, unreadable path |
| 3 | parse | unbalanced list, unterminated string |
| 4 | static | unbound variable, effect denial, module error, stale workspace |

Notes:

- `--typecheck` is a static-analysis tool, not a run: it keeps 0 (clean) /
  1 (diagnostics found) and prints the type report, not NDJSON.
- `--serve` and `--serve-async` always exit 0 on program errors.
- A `TypeError` that is only discovered while executing stays in the
  runtime bucket (1): the interpreter cannot tell a static TypeError from
  a runtime one until #5241 types every producer.

### JIT runtime errors

`--jit` keeps the same expected/got text and value kind as plain / `--ir`.
A failed cast or a non-numeric arithmetic operand names the expected and
actual types; the cast form also carries its line:column.

### Strict execution mode (`--strict-types`)

`aura --strict-types file.aura` (and `-e`) runs the static gate before any
top-level form executes: a type error prints the diagnostics, runs nothing,
and exits **4** (the static bucket). A type-correct program produces the
same result as the default face. Strict mode also enables the runtime
boundary contracts and the strict primitive behavior above.

`--preset prod` keeps the historical zero-cost policy: it does not enable
`--strict-types` by itself (the preset banner still names the capability
set). Pass both (`--strict-types --preset prod`) to enforce the static gate
and runtime contracts under prod.

`AURA_GRADUAL_PERMISSIVENESS` selects the gradual diagnostic face:

| Value | `--typecheck` behavior |
| --- | --- |
| `permissive` | gradual ground/argument mismatches are not reported (silenced) |
| `balanced` | reported as warnings (exit 1) |
| `strict` (and unset, the historical `--typecheck` face) | reported as type errors (exit 1) |

The diagnostic hint `set AURA_GRADUAL_PERMISSIVENESS=permissive to silence`
therefore matches the behavior: setting it to `permissive` removes the
diagnostic and returns 0 when nothing else failed. The knob also chooses
the runtime strict primitive behavior (`strict` enables it).

### Explicit Linear release

`(linear-drop x)` is the explicit release form for a Linear binding. It
marks `x` consumed statically and at runtime (plain / `--ir` / `--jit`), so
a later use or second `linear-drop` on `x` is a use-after-move / cannot-drop
error. The list primitive `(drop lst n)` is unchanged.

### Ownership (Linear) control flow

The static ownership pass is control-flow and interprocedural aware:
moves/drops of an outer linear binding inside a recursive lambda (named let
/ letrec) are rejected as repeated moves; a closure that captures a moved
or borrowed linear binding reports `use-after-move`; a function that moves
a parameter (`(define (consume v) (move v))`) marks the argument moved at
every call site; a linear binding that reaches scope exit still owned is a
`leaked-linear` diagnostic; and `set!` on a linear binding after a move or
while borrowed is rejected — a moved value cannot be rebound. Same-file
redefinition diagnostics are below.

### Same-file redefinition

A later top-level `(define name …)` or `(set! name (lambda …))` in the same
file that changes a global binding's type invalidates the definitions
referencing `name` (directly or transitively). `--typecheck` pre-binds the
final type and rechecks only that dependent subgraph, reporting the
redefinition location plus any affected call, and emits a
`rechecked N dependent definition(s)` note. A redefinition with the same
type produces no diagnostic.

### Cross-module signatures

`.aura-type` files start with `;; aura-type-format 2` and store one
canonical type expression per exported name (`f: (-> Int Int)`,
`mk: (forall x (List x))`, `box: (forall x (-> x (Variant (MkBox x))))`).
`generate-type-sigs` prints the full inferred type (composites, ADT
variants, `forall` polymorphic variables), never substituting `Any` for
those shapes, and uses the registry's real `TypeId` generation. The
loader still reads v1 `name: param1 param2 -> ret` lines and reports an
unsupported header version explicitly. `require` injects the imported
module's real signatures into the caller's type environment, and a
changed export return type makes the dependent module's `--typecheck`
fail.

### Type expressions

Annotation positions (`(: name T)`, `(: name T e)`, lambda parameters and
`(cast e T)`) accept a type expression:

| Form | Meaning |
| --- | --- |
| `Int`, `String`, `Bool`, `Float`, `Any`, `Void` | ground type |
| `(List T)` | homogeneous list (`(list 1 2)` has `(List Int)`) |
| `(Vector T)` | vector with element type `T` |
| `(Hash K V)` | hash table with key/value types |
| `(Pair A B)` | pair with head `A` and tail `B` |
| `(-> A B R)` | function from `A B` to `R` (nested `(-> (-> Int Int) Int Int)` works) |
| `(Maybe T)`, `(Box Int)` | ADT application, with type arguments substituted |

Examples:

```scheme
(: f (-> Int Int))            ; top-level signature: checked against the next (define f …)
(define xs (: xs (List Int) (list 1 2)))
(define (first (: xs (List Int))) (car xs))
(define y (cast 1.5 Float))   ; Float is a first-class cast target
```

A top-level `(: f (-> Int String))` is a declaration, not a value: it is a
runtime no-op and the following `define` must satisfy it. `declare-type`
remains the cross-module string-signature entry (for example
`(declare-type add "Int Int" "Int")`); module signatures are covered in
`docs/generated/stdlib-index.md`. An unknown type name in a cast or
annotation is a static error with a `did you mean` suggestion instead of a
silent fallback to `Any`.

### Gradual boundary contracts

A parameter annotation, `(: v T e)`, and a typed slot/return check are runtime
contracts across the typed ↔ untyped (`Any`) boundary. A violation raises a
catchable `TypeError` naming the expected and actual types and the blame
party (`caller` for an argument or dynamic supply, `callee` for a returned
contract), on plain / `--ir` / `--jit` alike. Legal values cross the
boundary unchanged.

Strict runtime mode is enabled by `--strict-types` (or
`AURA_GRADUAL_PERMISSIVENESS=strict`); `--preset prod` keeps the historical
zero-cost runtime policy unless strict is requested. In strict mode the
lenient primitives that otherwise return a silent default raise instead:
`string-length` and `string-byte-length` on a non-string raise a blamed
`TypeError`. In the default face they keep returning 0 (`#4472`).

### Uncalled function bodies

`--typecheck` walks every body, so an unbound name or type error inside a
function that is never called is still reported (exit 1). The executing
faces (plain / `--ir` / `--jit`) only evaluate reached code, so they exit 0
for that program. This is intentional: the static face is the whole-program
proof, and the runtime face reports only what ran.

## Migrating downstream

`aura-harness` and `aura-starter-kits` should:

1. Stop treating every non-zero exit as "program failed the same way".
   Branch on 2/3/4 for usage/parse/static and 1 for runtime; the buckets
   used to all be 1.
2. Prefer `--error-format=json` over scraping stderr. Read `code` for
   classification (it is stable), `span` for the location (1-based, byte
   columns), and `message`/`hint` for display.
3. If they speak `--serve`, read `kind` as a string now (it was the enum
   ordinal) and ignore `node_id` (no longer emitted). `code` and `span`
   are the portable fields.

No compatibility flag is kept for the old serve ordinal: the values moved
whenever `ErrorKind` gained a member, which is exactly why the schema now
carries the ident.
