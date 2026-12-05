# aura-evo-algos

Evolution and optimization algorithm families that left the standard library
(#5707, audit in `docs/stdlib/layering.md`): `abc`, `algo-select`, `ant`,
`boids`, `fss`, `hyper-heuristic`, `moead`, `negative`, `pareto`,
`portfolio`, `pso`, `qd`, `surrogate`, `swarm`. They depend only on std
(`std/evo-core`, `std/list`, ...).

`aura pkg lint` infers `exec` and `mutate`. `mutate` is the `hash-set!` sites
in the algorithm modules. `exec` is `portfolio:external`, which calls
`command-output` when no runner is supplied. `ant.aura` also calls `set-code`;
that call is reported as `unknown`, not as a capability, because the code it
installs is not visible statically. `io-read` is not declared: `read-file` is
the application's `has_capability` grant, and the effect table does not emit
it.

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
