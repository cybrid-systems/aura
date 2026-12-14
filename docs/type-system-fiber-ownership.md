# Cross-Fiber Ownership Rules (Design)

Issue #5947. Status: design agreed, implementation tracked separately.

## Model

Linear values are affine: at most one owner, and ownership moves explicitly.

| Operation | Effect on source | Effect on destination |
| --- | --- | --- |
| `(move x)` | `x` becomes Moved | caller receives the value |
| `(linear-drop x)` | `x` becomes Moved (released) | none |
| `(borrow x)` | read-only for the enclosing scope | immutable view |
| `(mut-borrow x)` | exclusive for the enclosing scope | mutable view |
| `fiber:spawn` closure capture | captured linear binding moves into the new fiber | child fiber owns it |
| `channel:send` with a Linear | payload moves to the channel | receiver owns it on `recv` |

`Linear` is **Send but not Share**:

- Sending a Linear across a fiber boundary or channel transfers ownership;
  the sender's binding becomes `Moved` statically (`--typecheck`) and at
  runtime (plain / `--ir` / `--jit`). A later use or second send/move is a
  use-after-move error.
- Sharing requires an immutable `(borrow x)` scoped to the caller, or a
  value whose type explicitly opts into sharing (cloneable value types).
  A borrow cannot outlive the enclosing scope and cannot cross a fiber
  boundary.
- Channel `send` consumes the Linear; `recv` produces an owned value.
  Sending a borrowed or already-moved value is rejected.
- `fiber-spawn` / `fiber:join` primitives accept and resume fibers with
  the same ownership rules as an ordinary call boundary.

## `o11` scenario expected behavior

```scheme
(define x (Linear (vector 1 2)))
(define t (fiber:spawn (lambda () (move x))))
(display (list "main-uses" (move x)))
```

- The closure captures `x`; evaluating `(move x)` inside the spawned body
  transfers ownership to the child fiber. Spawning itself does not grant
  the parent a second owner.
- The parent's `(move x)` is a use-after-move error in `--typecheck` and in
  every executing face (rc non-zero), before any output is produced.
- `fiber-spawn` spelled without the namespace is an unbound variable; the
  runtime primitive is `fiber:spawn`.

## Running the ownership cases

Default presets keep the fiber primitives but restrict effects; the
static face needs no sandbox:

```sh
./build/aura --typecheck tests/suite/m4.aura
```

Runtime fiber ownership case (dev face, sandbox off):

```sh
AURA_SANDBOX=off AURA_PIPELINE_STRICT=0 ./build/aura --preset dev --quiet \
  -e '(define x (Linear (vector 1 2))) (define t (fiber:spawn (lambda () (move x)))) (display (move x))'
```

Expected: the static face reports a use-after-move error for the parent
`(move x)` and the executing faces reject it at runtime, or with a
`fiber:join` after the child, the parent's move still fails because
ownership moved into the child.
