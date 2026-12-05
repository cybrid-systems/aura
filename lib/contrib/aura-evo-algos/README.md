# aura-evo-algos

Evolution and optimization algorithm families that left the standard library
(#5707, audit in `docs/stdlib/layering.md`): `abc`, `algo-select`, `ant`,
`boids`, `fss`, `hyper-heuristic`, `moead`, `negative`, `pareto`,
`portfolio`, `pso`, `qd`, `surrogate`, `swarm`. They depend only on std
(`std/evo-core`, `std/list`, ...).

This directory is laid out as the package: `aura.toml` declares it, and a
module is `aura-evo-algos/<name>`. Until the package has its own repository,
it ships with aura under `lib/contrib/`, which is not on the std search path.

Use it as a path dependency:

```toml
[dependencies]
aura-evo-algos = { path = "<aura>/lib/contrib/aura-evo-algos" }
```

```lisp
(require "aura-evo-algos/pareto" all:)
```

For one release `(require "std/<name>")` still loads the module from here and
prints one stderr warning that names this package.
