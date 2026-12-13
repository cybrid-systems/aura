# std/websocket — an RFC 6455 server (#5882)

`std/webhook` answers one HTTP request and closes the socket. A page that
must keep receiving alerts needs the connection to stay open and the server
to write more frames later. `std/websocket` is that server. It speaks the
same HTTP request line and headers as `std/webhook`, on the same
`tcp-listen` transport and the same fiber scheduler, then switches protocols.

## Threads and the scheduler

Each accepted socket is one reader fiber, and its writer is a second fiber.
On the file/`aura run` **thread backend** (the default) each of those is a
real OS thread, so 50 connections add about 100 threads. Run a service with
the scheduler backend instead:

```bash
aura run --preset prod --fiber-backend=scheduler
```

Then both fibers of a connection are M:N fibers on a bounded worker pool
(`--worker-threads=N`). The thread backend can also be bounded with
`--fiber-threads=N` (or `AURA_FIBER_THREADS`): at the cap `fiber:spawn`
returns `#f`, the accept loop answers `503`, and no further OS thread is
created. `"max-inflight"` independently caps accepted connections.

```aura
(require "std/websocket" all:)

(define s (ws:make (hash "path" "/ws" "max-frame" 65536)))
(ws:on-message! s (lambda (conn text) (ws:send! conn text)))
(ws:on-binary! s (lambda (conn bytes) (ws:send-bytes! conn bytes)))
(ws:start! s)
(ws:port s)                  ; ephemeral when "port" was 0
(ws:broadcast! s "alert")    ; one text frame to every open connection
(ws:stop! s)
```

## Handshake

The client sends a normal `GET` with `Upgrade: websocket`,
`Connection: Upgrade`, `Sec-WebSocket-Key`, and
`Sec-WebSocket-Version: 13`. The server answers `101 Switching Protocols`
and `Sec-WebSocket-Accept` (base64 of SHA-1 over the key and the RFC 6455
GUID). Bytes after the header block, if the client pipelined them, are the
first frames. Anything that is not that upgrade is a short HTTP answer and
the socket closes:

| request | answer |
|---------|--------|
| path not configured | `404` |
| auth hook returns `#f` | `401` |
| method other than `GET` | `405` |
| `Upgrade` / `Connection` missing | `426` |
| version other than 13, or a key that is not 16 decoded bytes | `400` |

`"path"` is `"/"` by default, a list of paths, or `#f` for any path except
`/healthz`, `/readyz`, and `/metrics`. Those three, and the health port
(`--health-port` / `AURA_HTTP_PORT`), are never served here.
`"auth"` is `(lambda (req) ...)`. With no hook the upgrade is allowed. A
hook that returns `#t` allows it, `#f` is `401`, and a response hash is
written as that HTTP answer. `req` is
`(hash "method" "path" "query" "headers" "version")` with header names in
lower case.

`"protocol"` is one token. When the client offers it, the `101` echoes
`Sec-WebSocket-Protocol`.

## Frames

Client frames must be masked. Server frames are not. RSV bits and unknown
opcodes close the connection with `1002`. One frame larger than
`"max-frame"` (default 65536, at least 125, at most 16 MiB), or a
reassembled message larger than `"max-message"` (default 262144), closes
with `1009`. More than `"max-fragments"` pieces (default 1024) is the same
`1009`. A finished text message that is not UTF-8 closes with `1007`.
Ping is answered with a pong of the same payload. A close frame is echoed
and the socket then shuts down.

`ws:send!` and `ws:send-bytes!` each write one frame. The payload has to
fit in `"max-frame"`. Fragmentation is accepted from the client; the
handlers see the whole message. `ws:on-message!` receives a string,
`ws:on-binary!` receives bytes, `ws:on-open!` receives the connection and
the HTTP request, and `ws:on-close!` receives the connection, the close
code, and the reason. Handlers are fixed once `ws:start!` has run.

## Fibers and broadcast

The accept loop is one fiber. Each connection adds a reader fiber and a
writer fiber. The reader is the only one that parses frames. The writer is
the only one that calls `tcp-send-bytes`. Both park in the non-blocking
socket waits (`tcp-recv-bytes-timeout`, `tcp-send-bytes`, `tcp-accept-timeout`)
and in `channel:recv`, so `fiber:cancel` reaches them.
`ws:broadcast!` and `ws:send!` only enqueue a frame; they are safe to call
from a handler or from any other fiber. Do not call them from inside the
accept loop. `ws:broadcast!` returns how many connections accepted the
frame, or `#f` when the server is stopped or the payload is too large.

`ws:close!` sends one close frame (default code 1000) and waits up to
`"close-timeout-ms"` for the peer. `ws:stop!` closes the listener, lets
in-flight connections finish (`"drain-ms"`), then cancels the ones still
running (`"cancel-ms"`).

`(ws:stats s)` reports `port`, `running`, `clients`, `inflight`,
`requests`, `opened`, `denied`, `rejected`, `failed`, `busy`, `messages`,
and `broadcasts`.

## Sharing the HTTP port (#5896)

`std/webhook` answers ordinary HTTP on a port. A page that also wants
alerts should not open a second listener. `"listen" #f` starts the
broadcast and stop loop without `tcp-listen`. The upgrade hook hands
the accepted socket to this server:

```aura
(define http (webhook:make (hash)))
(define live (ws:make (hash "path" "/ws" "listen" #f)))
(ws:on-message! live (lambda (conn text) (ws:send! conn text)))
(ws:start! live)
(webhook:on-upgrade! http
  (lambda (req sock)
    (if (string=? (hash-ref req "path") "/ws")
      (begin
        (ws:adopt! live sock req (hash-ref req "unread" ""))
        'taken)
      #f)))
(webhook:start! http)
```

`(ws:adopt! s sock req unread)` writes the `101` (or an HTTP error) and
runs the same reader and writer fibers as a connection this server
accepted. `req` is the request hash (`method`, `path`, `query`,
`headers`, `version`). `unread` is the bytes already read past that
HTTP message: a string, which is what `webhook:on-upgrade!` stores in
`"unread"` (the raw octets, including `0x00`), or a bytevector. Those
bytes are the first frames. The path, the auth hook and the handshake
checks are the same as on the listening path.

A normal return means this server owns `sock`. The upgrade hook returns
`'taken` and does not write or close. `#t` means a connection fiber was
started. `#f` means the socket was refused and closed (the server was
full, or the fiber did not start). An error — the server is not
started, `sock` is not a socket, `req` is not a hash, `unread` is
neither a string nor bytes — does not touch `sock`.

`ws:send!`, `ws:broadcast!` and `ws:stop!` include adopted connections.
Handlers are still fixed once `ws:start!` has run. Without `"listen" #f`,
`ws:start!` still binds its own port; adopt works on that server too.

## What it is not

No TLS, no per-message compression, no HTTP body on the upgrade. Put a
reverse proxy in front for browsers on the public internet. The default
bind is `127.0.0.1`. Needs the network effect (`--grant net`), the same way
`std/webhook` does. Without it, `ws:start!` refuses by name.

## Tests

`tests/suite/websocket.aura` drives the server with a raw socket: the RFC
6455 accept value, two text frames and a UTF-8 alert on one connection,
binary bytes including `0x00` and `0xFF`, ping/pong, a fragmented text
message with a ping between the pieces, close, frame and message limits,
the HTTP error statuses, auth, broadcast to two clients, a slow `on-open`
that does not stall the next handshake, and `ws:stop!`. One case serves
HTTP and WebSocket on the webhook port, including a frame that was
already read into `"unread"`. Another passes that frame only as the
`unread` argument, with nothing left in the socket.
