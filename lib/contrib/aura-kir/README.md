# aura-kir

The kernel EDSL and its code-generation backends, which left the standard
library (#5708, audit in `docs/stdlib/layering.md`): `cgen` (C), `kir`
(typed kernel IR), `kir-sched` (schedule rewrites), `kir-gpu` (CUDA C / PTX /
Triton), and `kir-build` (per-function native builds). They track GPU
targets, not the language release.

`kir-build` builds through `std/cbuild`, which stays in std (native-trial,
#5180, depends on it). Because the capability check judges std code by its
nearest non-std caller, this package declares `exec`, `io-write`, and
`mutate`. `exec` and `io-write` are the `command-output` and `write-file`
calls reached from `kir-build!` through `std/cbuild`. `mutate` is the
`hash-set!` memo tables in `cgen` and `kir-build`. `io-read` was dropped:
`read-file` is the application's `has_capability` grant, and the effect table
does not emit it, so declaring it did not change admission.

This directory is laid out as the package: `aura.toml` declares it, and a
module is `aura-kir/<name>`. Until the package has its own repository, it
ships with aura under `lib/contrib/`, which is not on the std search path.

```toml
[dependencies]
aura-kir = { path = "<aura>/lib/contrib/aura-kir" }
```

```lisp
(require "aura-kir/kir" all:)
```

For one release `(require "std/<name>")` still loads the module from here and
prints one stderr warning that names this package.
