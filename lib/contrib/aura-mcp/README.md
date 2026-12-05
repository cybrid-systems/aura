# aura-mcp

A Model Context Protocol client over stdio (#5416), which left the standard
library (#5709, audit in `docs/stdlib/layering.md`): the protocol version
follows the MCP spec, not the Aura release.

The client starts one short-lived server process per call through
`std/process` and keeps its JSON-RPC exchange in a temporary directory, so the
package declares `exec` and `io-write`. `exec` is the `shell` that runs the
server. `io-write` is `file-write`, which calls `write-file`. `io-read` was
dropped: `read-file` is the application's `has_capability` grant, and the
effect table does not emit it, so declaring it did not change admission.
Tool descriptions and results are returned as plain data; they never become
a capability or a grant.

This directory is laid out as the package: `aura.toml` declares it, and the
module is `aura-mcp/mcp`. Until the package has its own repository, it ships
with aura under `lib/contrib/`, which is not on the std search path.

```toml
[dependencies]
aura-mcp = { path = "<aura>/lib/contrib/aura-mcp" }
```

```lisp
(require "aura-mcp/mcp" all:)
(mcp:list-tools (mcp:client "python3 server.py"))
```

For one release `(require "std/mcp")` still loads the module from here and
prints one stderr warning that names this package.
