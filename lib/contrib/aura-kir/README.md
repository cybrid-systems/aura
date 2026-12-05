# aura-kir

The kernel EDSL and its code-generation backends, which left the standard
library (#5708, audit in `docs/stdlib/layering.md`): `cgen` (C), `kir`
(typed kernel IR), `kir-sched` (schedule rewrites), `kir-gpu` (CUDA C / PTX /
Triton), and `kir-build` (per-function native builds). They track GPU
targets, not the language release.

`kir-build` builds through `std/cbuild`, which stays in std (native-trial,
#5180, depends on it). Because the capability check judges std code by its
nearest non-std caller, this package declares `exec`, `io-read`, and `io-write`;
`mutate` covers the module-level memo tables that `cgen` and `kir-build` update
with `hash-set!`.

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
