# Native artifacts

A native artifact is a zstd-compressed ustar named
`<name>-<version>-<target>.tar.zst`. The targets are `linux-x86_64-gnu` and
`linux-arm64-gnu` (`linux-aarch64-gnu` is the same arm64 host). musl is later.
The archive holds `lib<name>_ext.so` (hyphens in the package name become
underscores) and `MANIFEST.json`.

`MANIFEST.json` names `abi` (1), `value_abi` (4), `link` (`dynamic` or
`static`), and `exports` (`name`, `sig`). Optional fields are `probe`, `libs`
(`soname`, `min`), and `license`. A static archive must name a license. A
dynamic archive is loaded after each declared soname; a missing library
reports that soname and its minimum version.

## Build

From a package that contains `native/ext.c`:

```
aura pkg build [--target linux-arm64-gnu|linux-x86_64-gnu] [--dest DIR]
```

The default target is the host (`linux-arm64-gnu` on aarch64). The default
directory is `dist/`. The command prints one JSON object with `target`, `url`,
and `sha256`. The same bytes are a no-op. Different bytes for that file name
are `error: artifact overwrite` and the file is left unchanged. The product
hash is written to `aura.lock.local` in this checkout. `aura.lock` is not
modified and nothing is uploaded.

`aura.lock.local` replaces the host artifact for this checkout only. A later
`aura pkg call <package> <symbol>` or a require of the package checks that
hash, unpacks the archive, and calls the export. The call prints one integer.

## Signature

An ed25519 signature covers the raw SHA-256 of the compressed archive, not the
hex text and not the index line. The index object and the lock may carry
optional `sig` and `key`, both or neither, each prefixed with `ed25519:`.
Official `aura-` artifacts must be signed by a key listed in the index
`config.json`. An unsigned community archive is refused unless the project
`aura.toml` contains `[allow-native]` and `<name> = true`. A local override is
the artifact this machine built, so it is not required to carry a signature.

`[allow-native] <name> = true` means full trust. Native code is not constrained
by the Aura sandbox. Process or Landlock isolation of an untrusted native
package is a later change. A package that declares `ffi`, or that has a
`[native]` table, fails to load until the application's `aura.toml` allows
that package. See [capabilities](capabilities.md).

The private release key stays in the CI secret of the package repository. It
is not stored in this source tree. The variable-time verifier used here is
not the standard-library crypto suite.

## Publish

Package repositories call `.github/workflows/pkg-native.yml`. That workflow
compiles `native/ext.c` for one target. Publishing uploads the archive to a
GitHub Release. Uploading an asset whose name already exists fails, so a
published file stays immutable. This repository does not upload a release and
does not open a pull request. A local `--dest` directory plus the overwrite
error is the same rule for a file that is already present.

`aura pkg call` loads the probe symbol from the archive. It does not call
`aura_ext_init`. A shared library that exports the stable extension ABI is
loaded with `ext:load`. See [the extension ABI](../abi/aura-ext.md). The
package manifest's `abi` / `value_abi` fields are the artifact contract, not
`AURA_EXT_ABI`.

## Start from the template

```
aura new native-package fastsum
cd fastsum && aura test && aura pkg build --dest dist
```

The template has `native/ext.c` with one probe symbol (`fastsum_probe`),
`native/MANIFEST.json` naming it, `capabilities = ["ffi"]`, and a CI job
that builds the host artifact. Add each artifact `{"target","url","sha256"}`
(plus `sig` and `key` for a signed one) to the `native` array of the index
line from `aura publish`. An application that depends on the package needs
`[allow-native] fastsum = true`; `aura pkg call fastsum fastsum_probe` then
prints the probe's integer.

Values, flags, zero-copy views, `BLOCKING` calls on the offload pool, and
`wait_fd` of the stable extension ABI are in
[the extension ABI](../abi/aura-ext.md). The loader checks `aura_ext_abi` and `aura_ext_value_abi` before `aura_ext_init`;
a major mismatch fails the load with a queryable error, so rebuild the
artifact when either version changes.
