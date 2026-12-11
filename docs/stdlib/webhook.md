# std/webhook — an inbound HTTP server for callbacks (#5415)

A personal runtime has to receive callbacks: a webhook from a service, a
POST from a script. Aura had two things that look like it and are not:

| Listener | What it is | Why it is not a webhook server |
|----------|-----------|-------------------------------|
| `--health-port` / `AURA_HTTP_PORT` (`src/serve/http_health.h`, #677) | the ops listener: `/healthz`, `/readyz`, `/metrics` on **every interface** (`INADDR_ANY`), no authentication, one 2048-byte read per request | it answers three fixed paths; it has no routes, no authentication and no body |
| `--serve` / `--serve-async` | the stdin line protocol for evaluation (`embedding.md`) | not HTTP |
| `std/socket` | raw `tcp-*` transport | the application had to write HTTP by hand (`examples/live-tune/server.aura`) |

`std/webhook` is the application-facing server: a stdlib module over the
`tcp-*` transport with routes, a body limit, an authentication hook and an
audit trail.

```aura
(require "std/webhook" all:)

(define s (webhook:make (hash "auth" (webhook:token-auth token))))  ; token from the secret store (#5417)
(webhook:route! s "/hook" (list "POST")
  (lambda (req)
    (hash "status" 200 "body" "ok" "headers" (hash "Content-Type" "text/plain"))))
(webhook:start! s)
(webhook:port s)             ; the bound port (0 asked for an ephemeral one)
(webhook:stats s)            ; counters
(webhook:audit s 10)         ; the last 10 request records
(webhook:stop! s)
```

A request is `(hash "method" "path" "query" "headers" "body" "content-length" "params" "version")`:
`path` has no query string, `query` is the raw query, `headers` is keyed by
lower-case name, `params` is the `:name` captures (an empty hash on an exact
path), `version` is the request-line token (`HTTP/1.1`). A handler answers a
string (200, `text/plain`) or a hash with `status`, `body` and `headers`; an
error it raises is answered 500. A `stream` procedure on that hash writes a
chunked body (`webhook:stream`, `webhook:sse`).
Response header names must be RFC token characters and values may not
contain CR, LF, NUL, other CTLs or DEL; an unsafe name/value is answered
`500 invalid response header` instead of being written (#5454).

## Boundary with the health server

| | health listener | `std/webhook` |
|---|---|---|
| bind | every interface | `127.0.0.1` unless `"host"` says otherwise |
| port | `--health-port` / `AURA_HTTP_PORT` | its own; `webhook:make` refuses the health port (`"health-port"`, default `AURA_HTTP_PORT`) |
| paths | `/healthz` `/readyz` `/metrics` | those three are refused as routes (`webhook:route!` raises) and answered 404, never handed to a handler |
| authentication | none | an explicit hook; with no hook, **reads pass and every write is refused 401** |

The ops port stays an ops port. Nothing in this module reads or writes it,
and a webhook server cannot be talked into sharing it.

## Authentication

`"auth"` on the server or on a route is `(lambda (req) ...)`:

| the hook answers | the request gets |
|------------------|------------------|
| `#t` | the handler |
| `#f` | `401` + `WWW-Authenticate: Bearer` |
| a response hash | that response (a `429` with `Retry-After`, a `403`, ...) |
| anything else, or an error | `403` / `401` |

Order: a route's own hook, then `"public" #t` on the route (anonymous
requests, hook or not), then the server's hook, then — with no hook
anywhere — `GET` / `HEAD` / `OPTIONS` pass and `POST` / `PUT` / `PATCH` /
`DELETE` get `401`. A route that must take anonymous writes says so:
`(webhook:route! s "/incoming" (list "POST") handler (hash "public" #t))`.

`(webhook:token-auth token)` builds the hook for `Authorization: Bearer
<token>`: it compares every code point before the verdict, so the answer
time does not reveal where two tokens differ. The token itself belongs in a
secret store, not in source or environment (#5417).

## Routing (#5883)

`webhook:route!` takes a path pattern. A segment `:name` captures one
path segment (`name` matches `[A-Za-z_][A-Za-z0-9_-]*`). `/calls/:id` does
not match `/calls` or `/calls/a/b`. The captured text is percent-decoded
(`%2F` is a slash inside the segment, not a separator) and stored in
`params`. Two registrations on the same path with different methods both
run: the method selects the route, and a miss is `405` whose `Allow` lists
every method registered for that path, in registration order. A literal
segment outranks a parameter (`/calls/new` beats `/calls/:id`), and an equal
pattern keeps the earlier route. A route that takes `GET` takes `HEAD` too.

```aura
(webhook:route! s "/items" (list "GET") (lambda (req) "list"))
(webhook:route! s "/items" (list "POST") (lambda (req) "made") (hash "public" #t))
(webhook:route! s "/calls/:id/events" (list "GET")
  (lambda (req) (hash-ref (hash-ref req "params") "id")))
```

## Streaming responses (#5883)

A handler may return a hash with a `stream` procedure instead of a finished
body. The procedure is called with `write!`. Each string is one chunk
(`Transfer-Encoding: chunked`, size in UTF-8 bytes). `write!` returns `#f`
when the socket stops accepting; an empty string is not a chunk. `HEAD`
sends the headers and does not run the procedure.

```aura
(webhook:route! s "/feed" (list "GET")
  (lambda (req)
    (webhook:stream (lambda (write!)
                      (write! "one\n")
                      (write! "two\n")))))

(webhook:route! s "/events" (list "GET")
  (lambda (req)
    (webhook:sse (lambda (send!)
                   (send! "hello")
                   (send! "ping" (hash "event" "tick" "id" "9"))))))
```

`webhook:sse` sets `Content-Type: text/event-stream`, `Cache-Control: no-cache`
and `X-Accel-Buffering: no`. An optional headers hash overrides those.
The stream runs on the request fiber, so `fiber:sleep` between chunks is a
safepoint and does not stall the accept loop. Request bodies are still
`Content-Length` only: `Transfer-Encoding` on the request is `501`.

## Keep-alive (#5883)

The default answer is `Connection: close`, one request, then the socket
closes. That is what a client that reads until EOF already does. A request
that sends `Connection: keep-alive` is answered `Connection: keep-alive` and
the same fiber reads the next request (bytes already pulled past
`Content-Length` are the next message, not discarded). `"keep-alive" #t` on
`webhook:make` makes a bare HTTP/1.1 request persist the same way.
`Connection: close` always wins. `"max-requests"` (100) caps one connection;
`"keepalive-timeout-ms"` (5000) is the idle gap. A partial next head still
uses the header budget and answers `408`. A refusal that did not read the
body (`drain`) does not persist.

## Upgrade hook (#5882)

`(webhook:on-upgrade! s hook)` registers `(lambda (req sock) ...)`. It runs
on the request fiber when the `Upgrade` header is non-empty, after the body
is consumed, **before** routing and **before** the auth hook — the hook
authenticates itself. `req` has `"unread"`, the bytes already read past this
HTTP message (often `""`). Return `#f` to decline and route as normal HTTP.
Return a response hash and this server sends it. Return `'taken` once the
hook owns `sock`: this server does not write and does not close. Set the
hook before `webhook:start!`. A protocol that runs on this fiber holds the
in-flight slot until it returns. A protocol that spawns a fiber and returns
`'taken` releases the slot and must close `sock` itself.
`std/websocket`'s `(ws:adopt! s sock req unread)` is that protocol: pass
`sock`, `req`, and `(hash-ref req "unread" "")`, then return `'taken`.
The two servers then share this port. See [websocket.md](websocket.md).

## Request handling

- **HTTP/1.1** request line + headers + a body with `Content-Length`.
  Accept, receive and send park the calling fiber on the non-blocking
  socket (#5716); they do not spin. A route that takes `GET` takes `HEAD`
  too (same handler, no body on the wire).
- **Each request is handled on its own fiber.** The server fiber only
  accepts and accounts; the accept loop keeps serving while a handler
  works, up to `"max-inflight"` (16) at a time; beyond that a connection is
  answered `503` at once. The accept loop drains every ready connection
  before its 1 ms idle tick (#5451), so a burst does not pay one tick per
  connection; the listener's backlog is the kernel maximum (`SOMAXCONN`).
- **Cancellable.** The server fiber sleeps between polls and every handler
  sleeps in its own waits, so `fiber:cancel` reaches them at the next
  safepoint. `(webhook:stop! s)` is the orderly form: it closes the
  listener first (no new request), lets the requests in flight finish
  (`"drain-ms"`), cancels the handlers still running and waits for them to
  reach their safepoint (`"cancel-ms"`), stops the server fiber, and keeps
  the audit trail for `webhook:audit`. It answers `#t` only once no
  handler runs; a handler that never reaches a safepoint (a CPU-bound body)
  cannot be cancelled, and `stop!` then raises
  `webhook:stop!: N handler(s) still running` instead of answering `#t`
  with it alive (Issue #5436). A request cancelled this way is closed
  without a response. If the server fiber is already gone (cancelled by
  hand or crashed), `stop!` closes the listener itself after a 500 ms close
  wait, skips the stop handshake, releases `running`, and lets the same
  port be listened on again (#5452); the normal path never closes the
  listener twice.
- **Limits** (`webhook:make`): `"max-body"` bytes (65536) — `413` as soon
  as the head announces more; `"max-header"` bytes (16384) — `431`;
  `"max-inflight"` (16); `"read-timeout-ms"` (2000) — the default total
  budget for each of the request head and the body, with `"header-timeout-ms"`
  / `"body-timeout-ms"` overriding it per phase;   `"close-drain-ms"` (250)
  — the shutdown/drain window after a refusal; `"drain-ms"` (15000) and
  `"cancel-ms"` (5000), the two windows of `webhook:stop!`; `"keep-alive"`
  (`#f`), `"max-requests"` (100) and `"keepalive-timeout-ms"` (5000).
- **Read deadlines.** A peer that sends a partial head or body and stalls is
  answered `408 Request Timeout` when its phase budget (`"read-timeout-ms"`,
  default 2 s; `"header-timeout-ms"` / `"body-timeout-ms"` override it)
  expires, so it cannot hold an in-flight slot indefinitely. The
  budget is total for the phase, not per `recv`. A refusal written before the
  request body was consumed (`408`, `413`, `431`, `501`, `503`) shuts the
  write side down (`shutdown(SHUT_WR)`), drains/discards the peer's remaining
  bytes for up to `"close-drain-ms"`, and only then closes, so the client can
  read the status line and body instead of getting `ECONNRESET` from a close
  with unread data (#5450).
- **Not supported:** request `Transfer-Encoding: chunked` (`501`), multipart
  or form decoding, TLS. Response chunked and keep-alive are supported
  (#5883). `Expect: 100-continue` gets its go-ahead.

A body is UTF-8 **text**: the transport decodes bytes into a string, so
binary payloads are not preserved (a `0x00` byte is dropped, invalid
sequences become replacement characters). JSON webhooks are text.

`Content-Length` is one decimal non-negative integer. A value that is not
1\*DIGIT (after the optional whitespace HTTP allows around a field value),
or a repeated `Content-Length`, is answered `400`; it is never treated as
zero. The body is exactly the announced number of bytes: bytes received
past it in the same read are discarded (#5453). A body shorter than the
announcement is `400 short body` (or `408` when the read budget expires).

Body and response lengths use `string-byte-length`, an O(1) count of the
stored UTF-8 bytes (not the code-point count of `string-length`). The
request reader collects chunks and concatenates them once, and
`tcp-send` can resume from a byte offset, so the request path is linear
and a 64 KiB body/response stays in milliseconds (#5448).

### Threads

Nothing is shared between threads except atomics and channels
([fiber-spawn.md](fiber-spawn.md)). The counters are `atomic:counter`s.
The audit trail belongs to the server fiber: handlers hand it records
through a channel (the transport deep-copies them), and `webhook:audit`
asks the server fiber through the control channel. `webhook:stop!` is the
one writer of the caller's server hash after start.

## Audit and counters

`(webhook:stats s)` → `requests`, `ok`, `denied` (401/403), `rejected`
(other 4xx), `failed` (5xx), `busy` (503), `inflight`, `running`, `port`,
`routes`.

`(webhook:audit s [n])` → the newest n of the last 256 records, each
`(hash "id" "method" "path" "status" "ms" "bytes")`. After `webhook:stop!`
the trail is still readable: the server fiber hands it over on its way
out.

## What it is not, and where it does not run

- Not a reverse proxy: put TLS in front of it. Path patterns and methods
  are routed here (#5883); a prefix mount is still the proxy's job.
- **Both backends.** On `--serve-async` the transport's accept and
  receive waits park the calling fiber in the scheduler's epoll set
  (#5727), so an idle connection or listener does not hold a worker.
  `tcp-connect` and `tcp-send` still block their fiber for the kernel call.
- **Stop the server before the process exits.** A server fiber that
  outlives the evaluator is detached at teardown and then touches freed
  state: measured as a `SIGSEGV` in `StringPool::intern_epoch` after the
  `[fiber:drain]` warning. `webhook:stop!` joins it. A handler it could not
  cancel is a different matter: the runtime ends the process itself at
  that point, with the status the run had decided on, rather than tearing
  the evaluator down under it ([fiber-spawn.md](fiber-spawn.md)).
- Needs the network effect (`--grant net`). On the default Restricted face
  `webhook:start!` answers `could not listen on ...: effect-denied:
  network not granted ... op=tcp-listen`; under `AURA_SANDBOX=strict` the
  `(require "std/webhook")` itself fails.
- A refusal is written before the body is read, then the write side is
  shut down and the peer's remaining bytes are drained/discarded for up to
  `"close-drain-ms"` (250 ms) before close; a client that is still sending
  reads the status line and body instead of a reset. A peer that keeps
  sending past that window is closed anyway.

## Acceptance evidence

`tests/suite/webhook.aura` (the client is a raw socket in the same
process): an authenticated `POST` reaches the handler with its body and
custom response headers; a write without credentials, with a wrong token,
or with a bare token is `401` and the handler never runs; with no hook
reads pass and writes are refused while a `"public"` route takes the
anonymous write; a route's own hook decides and a hook can answer with a
response; the health paths are refused as routes and answered 404; the
health port is refused; an oversized body is `413` before the handler;
chunked is `501`, garbage is `400`, unknown path `404`, wrong method `405`
with `Allow`; a raising handler is `500`; `HEAD` on a `GET` route and
`Expect: 100-continue`; the accept loop serves a fast request while a slow
handler sleeps; `stop` closes the listener and keeps the audit trail. For
#5450: 16 half-sent request heads each time out with a complete `408` and
free their in-flight slots (a following normal request is `200`); a head
with `Content-Length` but no body answers `408`; a busy `503` is readable to
its body. For #5451: a 200-connection burst is accepted and answered `200`
without a reset (the old 5 ms tick and backlog 16 stalled the tail). For
#5453: a `Content-Length: 5` request that sends `helloEXTRA` hands the
handler `hello`; `abc`, `5, 5`, `0x10`, `5 5`, empty, `+5`, `5.0`, `-5`,
`1e1` and a repeated `Content-Length` are all `400`. For #5454: a
response header value containing `\r\nInjected: yes`, and a header name
containing the same, both answer `500` and no `Injected` line is written.
For #5883: `GET` and `POST` registered separately on `/items` each reach
their handler, and `PUT` is `405` with both methods in `Allow`;
`/calls/:id/events` captures `id` (percent-decoded) and `/calls/new` beats
`/calls/:id`; a `webhook:sse` body reassembles to `text/event-stream`
frames; a chunked stream's two writes reassemble; `Connection: keep-alive`
serves two requests on one socket; an upgrade hook that returns `'taken`
owns the socket, `#f` falls through, and a response hash is sent as HTTP.
