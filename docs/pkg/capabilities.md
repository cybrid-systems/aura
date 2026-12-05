# Package capabilities

A package declares the capabilities it needs:

```
[package]
name = "netpkg"
version = "0.1.0"
capabilities = ["network"]
```

The names are `network`, `io-read`, `io-write`, `exec`, `ffi`, `mutate`, and
`self-evo`. Any other string is kept by the manifest parser and grants nothing.

The application grants capabilities with `--grant`, `--preset`, or `preset`
in its `aura.toml`. Code that runs as a package is admitted only for the
intersection of that grant and the package's declaration. The application
itself is `root` and is not intersected. `std` runs with the nearest non-std
caller: a package that calls `std/net` is judged by that package's declaration.

A denial names the package and the capability.

- The package omitted it: `effect-denied: network not declared by package netpkg; hint: add network to [package] capabilities in netpkg's aura.toml`
- The application did not grant it: `effect-denied: network not granted to package netpkg; hint: grant network in the application (--grant or the preset in aura.toml)`

`ffi`, and a `[native]` table, also need `[allow-native] <name> = true` in the
application `aura.toml` or the package fails to load. Allowing native code is
full trust: it runs outside the Aura sandbox. See [native artifacts](native.md).

`aura pkg audit` lists each path dependency and each `vendor/*/aura.toml`
package. It prints the declaration and the capabilities this application
allows. It does not fetch and it does not write `aura.lock`. `--preset` and
`--grant` use the same tokens as `aura run`.

Code installed with `set-code` / `eval-current` belongs to the application.
It does not keep the package's declaration, and it does not gain capabilities
the application did not grant.
