# std/net — HTTP client

`(require "std/net" all:)` installs the host primitives `http-get`,
`http-post` and `http-request` (the same install as `std/socket` and
`std/llm`) and the URL helpers in `lib/std/net.aura`. Needs the network
effect (`--grant net`).

## http-request (#5884)

```aura
(http-request method url body headers [timeout-sec])
```

| argument | meaning |
|----------|---------|
| `method` | `GET` `POST` `PUT` `PATCH` `DELETE` `HEAD` `OPTIONS` (any case) |
| `url` | `http://` or `https://` only |
| `body` | a string, or `#f` / `()` when there is none |
| `headers` | a hash of string name → string value, or `#f` / `()` |
| `timeout-sec` | optional total budget in seconds (1..86400). Absent uses `AURA_HTTP_TIMEOUT`, then 120 |

A completed transfer returns the response **body** string. An empty body
is `""`. The HTTP status is not a failure: a 404 body is returned the same
way `http-get` returns it. A transport failure, a bad argument, a header
that contains CR, LF or NUL, or an unsupported method is an error value
whose text starts with `http-request:` — not `""`.

`Content-Length` is the body's UTF-8 **byte** size (`string-byte-length`,
the size libcurl is given). A caller-supplied `Content-Length` or
`Transfer-Encoding` is ignored. Other headers are sent as given. libcurl
still supplies `Content-Type: application/x-www-form-urlencoded` on a
`POST` that did not set one. `GET` and `HEAD` follow redirects; other
methods do not. Redirects stay on `http` / `https`.

```aura
(http-request "GET" "http://127.0.0.1:8080/items" ""
              (hash "Authorization" "Bearer secret"))
(http-request "POST" url "{\"a\":1}"
              (hash "Content-Type" "application/json"
                    "Authorization" "Bearer secret"))
```

`héllo` is 5 code points and 6 bytes. The request's `Content-Length` is 6.

## http-get and http-post

```aura
(http-get url)
(http-get url timeout-sec)
(http-get url headers)
(http-get url headers timeout-sec)

(http-post url body)
(http-post url body bearer)          ; Authorization: Bearer <bearer>
(http-post url body timeout-sec)
(http-post url body bearer timeout-sec)
(http-post url body headers)
(http-post url body bearer headers)
(http-post url body headers timeout-sec)
(http-post url body bearer timeout-sec headers)
```

`http-post`'s string third argument is still the bearer token `std/llm`
sends. A hash in any later slot is a headers table (#5884), same rules as
`http-request` (CR/LF rejected, `Content-Length` taken from the body
bytes). When the caller does not set `Content-Type`, `http-post` still
sends `application/json`. A headers hash is sent on the libcurl path; the
curl CLI fallback has no general header table and answers
`http-post: libcurl unavailable` if libcurl is not loaded.

Transport failures are `http-get:` / `http-post:` errors (#5267), not
empty strings. `http-get-json`, `http-post-json` and `fetch-try` still
collapse those errors to `()` / `""`.
