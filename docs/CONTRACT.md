# Behaviour contract

What the server does, exactly. Code and tests both follow this file.

## Command line
`faststore [--host IPv4] [--port N] [--root DIR] [--threads N] [--max-connections N]
[--max-upload-bytes N] [--idle-timeout SEC] [--header-timeout SEC] [--cors-origin ORIGIN]
[--ui FILE] [--no-sendfile] [--no-access-log] [--help]`

- Both `--port 8080` and `--port=8080` work. Bad values: message on stderr, exit code 2.
- `--port 0` picks a free port. `FASTSTORE_TOKEN` is read from the environment.
- When ready, prints exactly one line to stdout and flushes: `faststore listening on 127.0.0.1:8080`
- Access log: one line per request on stderr, unless `--no-access-log` is given.
  Requests that were cut off end with `aborted`. Lines are dropped if the log reader is too slow.
  SIGINT or SIGTERM: clean shutdown, exit code 0.

## Responses
Every response has `Content-Length` (except 204), `Connection: keep-alive` or `close`, and
`X-Content-Type-Options: nosniff`. Errors have a JSON body: `{"error":"text"}`.

| Request | Result |
|---|---|
| GET or HEAD `/health` | 200 `{"status":"ok"}` |
| GET or HEAD `/metrics` | 200 Prometheus text: `faststore_connections_open`, `faststore_connections_total`, `faststore_requests_total`, `faststore_bytes_sent_total`, `faststore_bytes_received_total`, `faststore_uptime_seconds` |
| GET or HEAD `/` | 200 the `--ui` page as `text/html; charset=utf-8`, or 404 without `--ui` |
| GET or HEAD `/files` | 200 `[{"name":"a.txt","size":3}]`, sorted by name, or `[]` |
| GET or HEAD `/files/{name}` | 200 with `ETag`, `Accept-Ranges: bytes`, `Content-Type: application/octet-stream`, `Content-Disposition: attachment; filename="{name}"` |
| ... with one satisfiable `Range` | 206 with `Content-Range: bytes first-last/size` |
| ... with an unsatisfiable `Range` | 416 with `Content-Range: bytes */size` |
| ... with `If-Range` that is not the current ETag | the range is ignored: 200, whole file |
| PUT `/files/{name}` | 201 if new, 204 if it replaced a file |
| DELETE `/files/{name}` | 204, or 404 |
| OPTIONS on any known path | 204 with `Allow` |
| Invalid file name | 400 (OPTIONS does not check names) |
| Unknown path or file | 404 |
| Other method on a known path | 405 with `Allow` |

- PUT and DELETE need `Authorization: Bearer <token>`; otherwise 401 with `WWW-Authenticate: Bearer`.
  With no token configured they always give 401.
- PUT check order: 401, 400 name, 411 no length, 400 `Content-Range` (partial uploads are not supported), 413 too large, 507 no space. (400 for both
  `Content-Length` and `Transfer-Encoding`, and 501 for chunked, come first, from the parser.)
- A PUT rejected early closes the connection. `Expect: 100-continue` gets `HTTP/1.1 100 Continue`
  only if the upload is accepted.
- A body on any method other than PUT gives 413 if its length is above 0.
- Headers over 16 KiB: 431. Too many connections: 503, best effort, then close.
- Idle connections and slow headers are closed without a reply.
- An upload that breaks off leaves nothing visible in `/files` and no temp file.
- With `--cors-origin O`, a request whose `Origin` equals `O` gets `Access-Control-Allow-Origin: O`,
  `Vary: Origin` and `Access-Control-Expose-Headers: ETag, Content-Range, Accept-Ranges`. Its OPTIONS
  reply also has `Access-Control-Allow-Methods: GET, HEAD, PUT, DELETE, OPTIONS` and
  `Access-Control-Allow-Headers: Authorization, Content-Type, Range, If-Range`. Other origins get none of these.
- The replies to `/files` may use 64 MiB of memory for all clients together; beyond that, 503.
- `--max-connections` is lowered at start-up, with a warning, if the open file limit is too small for it.
- PUT gives 400 if the name belongs to a folder or anything else that is not a regular file.
- If the disk reports an error while the folder is synced after an upload, the reply is 500 although
  the new file may already be visible.
