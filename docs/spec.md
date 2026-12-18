# ggmcp — specification

ggmcp is a Model Context Protocol (MCP) server in C++17. It exposes tools over
streamable HTTP. This document defines the contract: messages, endpoints, tool
names and arguments, errors, and the command-line interface. It deliberately leaves
internal structure and implementation choices open.

## 1. Scope

- Protocol versions: `2024-11-05`, `2025-03-26`, `2025-06-18` (newest offered).
- Tools only. `resources/list` and `prompts/list` return empty lists for
  compatibility; there is no sampling, elicitation, roots or logging.
- Transport: streamable HTTP only.
- Browser clients: CORS is available and on by default.
- HTTP sessions are in-memory. They do not expire, are not capped, and are lost on
  restart.
- Not a sandbox. File tools enforce a path boundary; `bash` does not.
- No TLS, no SSE streams or server-originated messages, no `Last-Event-ID`
  resumption, no JSON-RPC batching.
- Authorization is a shared bearer token.

## 2. Protocol

All messages are JSON-RPC 2.0. A request carries an `id`; a notification does not.

### 2.1 Methods

| Method | Kind | Result |
| --- | --- | --- |
| `initialize` | request | handshake result |
| `notifications/initialized` | notification | none |
| `ping` | request | `{}` |
| `tools/list` | request | `{"tools": [...]}` |
| `tools/call` | request | tool result |
| `resources/list` | request | `{"resources": []}` |
| `prompts/list` | request | `{"prompts": []}` |

- An unknown method is a JSON-RPC error `-32601`.
- A JSON array, a body that is not an object, a missing or non-`"2.0"` `jsonrpc`
  field, a missing or non-string `method`, or an `id` that is not null, a string or
  a number is a JSON-RPC error `-32600`.
- Invalid params are `-32602`; an unexpected internal failure is `-32603`.
- JSON-RPC errors are sent at HTTP `200`.
- A notification that is accepted answers HTTP `202` with an empty body.

### 2.2 initialize

The `initialize` request carries an object `params`. `protocolVersion` is an
optional string (default `2025-06-18`); a non-string value is `-32602`.
`capabilities` and `clientInfo` are accepted and ignored.

The result is:

```json
{
  "protocolVersion": "...",
  "capabilities": { "tools": {} },
  "serverInfo": { "name": "ggmcp", "title": "ggmcp", "version": "..." }
}
```

- If `protocolVersion` is one of the three supported versions, it is echoed;
  otherwise the newest version, `2025-06-18`, is returned.
- `serverInfo.name` and `serverInfo.title` are `ggmcp`; `serverInfo.version` is the
  server version.
- If `--instructions` is set to a non-empty string, the result also carries
  `instructions` as a string.
- On HTTP, the server issues a session id in the `Mcp-Session-Id` response header
  unless the session policy is `stateless`.
- In `lenient` and `strict`, `initialize` with an `Mcp-Session-Id` that names an
  open session is a JSON-RPC `-32600` error; an id that names no session is `404`
  with the plain-text body `unknown session`. In `stateless`, the header is ignored.

### 2.3 notifications/initialized

This notification completes the handshake. It marks the session as initialized when
a valid `Mcp-Session-Id` is sent. In `strict`, that mark is required before other
requests on the session are served, except `ping` and `notifications/initialized`
itself. A notification has no result and answers `202` with an empty body.

### 2.4 ping

Returns an empty result object, `{}`. In `strict`, `ping` is allowed without a
session and before the handshake. Its `params` may be an object or an array; any
other value is `-32602`.

### 2.5 tools/list

Returns:

```json
{ "tools": [ { "name": "...", "description": "...", "inputSchema": {} } ] }
```

The list contains exactly the tools enabled on this instance, in this order:
`hello`, `echo`, `utc_now`, `whoami`, `read`, `write`, `edit`, `bash`, omitting
`read`, `write`, `edit` under `--no-file-tools` and `bash` under `--no-bash`.
`name` is the published name (see §3.1); `description` is human-readable;
`inputSchema` is a JSON Schema object describing the arguments in §3.2, with
required arguments listed in `required`. `params` must be an object when present.

The names `tools/list` publishes are the only names `tools/call` accepts.

### 2.6 tools/call

Params:

```json
{ "name": "...", "arguments": {} }
```

`name` is required and must be a string; `arguments` is optional and, when present,
must be an object (null is treated as an empty object). Missing or non-string
`name`, non-object `arguments`, or an unknown name are JSON-RPC `-32602` errors.
The error for an unknown name says which prefix the server publishes.

The result is:

```json
{ "content": [ { "type": "text", "text": "..." } ], "isError": false }
```

A successful call returns one text content block. A tool failure is not a protocol
error: `isError` is `true` and the text is the tool's failure text (see §3.3).
Invalid tool arguments are `-32602`; see §3.3 for the distinction.

### 2.7 resources/list and prompts/list

Both return empty lists. `params` must be an object when present.

## 3. Tools

### 3.1 Naming

Bare tool names are `hello`, `echo`, `utc_now`, `whoami`, `read`, `write`, `edit` and
`bash`. Every tool is published as `<alias>-<bare>`, so with the default alias
`bash` reaches the wire as `mcp-bash`. `--alias` changes the prefix; an empty alias
publishes the bare names.

`tools/list` publishes the prefixed names and `tools/call` accepts only what it
published. Under a non-empty alias, a bare name is an unknown tool; the error says
which prefix the server publishes.

Always enabled: `hello`, `echo`, `utc_now`, `whoami`.

Enabled by default, disabled with `--no-file-tools`: `read`, `write`, `edit`.

Enabled by default, disabled with `--no-bash`: `bash`.

### 3.2 Tool definitions

| Tool | Arguments | Result text |
| --- | --- | --- |
| `hello` | `name?` string, `loud?` boolean | greeting |
| `echo` | `message` string | the message unchanged |
| `utc_now` | none | ISO-8601 UTC time and epoch milliseconds |
| `whoami` | none | root, confinement, peer, transport, session |
| `read` | `path` string, `offset?` integer, `limit?` integer | selected file bytes |
| `write` | `path` string, `content` string, `append?` boolean | bytes written or appended |
| `edit` | `path` string, `edits` array | edits applied |
| `bash` | `command` string, `timeout?` number | exit code, stdout, stderr, timeout |

- `hello`: `name` defaults to `world`; `loud` defaults to `false` and uppercases the
  greeting. The text is `Hello, <name>!`.
- `echo`: returns `message` unchanged.
- `utc_now`: reports the current UTC time as ISO-8601 with milliseconds and the
  same instant in epoch milliseconds, for example
  `<iso8601> (epoch_ms=<millis> millis)`.
- `whoami`: reports the root path, whether confinement is enabled, the peer
  address, the transport (`streamable-http`), and the session id (`none` when there
  is no session).
- `read`: `path` is required. `offset` is the first line to read, 1-based, default
  1. `limit` is the number of lines to return; omitted means all remaining lines,
  and `0` returns no lines. The selected lines are returned as text, including
  their line endings. The bytes are not decoded or validated: binary and non-UTF-8
  content is returned as found. Directories are refused.
- `write`: `path` and `content` are required; `append` defaults to `false`. A
  replace is atomic: a reader sees the old content or the new content, never a
  mixture, and a failed replace leaves the target untouched and no temporary file
  behind. An append adds to the end of the file. Missing parent directories under
  the root are created; if the write fails, directories created for it are removed.
  The result reports whether it wrote or appended, the number of bytes, and the
  requested path.
- `edit`: `path` is required. `edits` is an array of objects, each with a non-empty
  `oldText`, a `newText`, and an optional `replace` boolean (default `false`).
  Edits apply in order. Without `replace`, an edit replaces the first occurrence;
  with `replace`, every occurrence. Every edit must match at least one occurrence,
  and the whole operation is all-or-nothing: if any edit fails, no edit is written.
  An empty `edits` array is accepted and applies nothing. The result reports the
  number of edits applied.
- `bash`: `command` is required. `timeout` is seconds, default 60; it must be a
  positive number and values above 86400 are capped at 86400. The command runs
  through `/bin/sh -c` on POSIX and `cmd.exe /c` on Windows and is stopped when the
  timeout expires. The result reports the exit code, stdout, stderr and whether the
  command timed out; a timeout reports exit code 124. A non-zero exit or a timeout
  sets `isError` to `true`. `bash` is not confined by `--fs-root`.

### 3.3 Tool results

A successful tool call returns `isError: false` and one text content block.

A tool that cannot perform its operation returns `isError: true` and a text
explanation. This includes path and file errors, out-of-range arguments such as a
read `offset` below 1, a negative `limit` or a non-positive `bash` timeout, an
`edit` whose `oldText` is empty or does not match, and a `bash` command that exits
non-zero or times out.

Missing required arguments, arguments of the wrong JSON type, a non-array `edits`,
and an unknown tool name are JSON-RPC `-32602` errors, not `isError`.

## 4. File access and confinement

- `--fs-root PATH` is the root for `read`, `write` and `edit`. It must be an
  existing, readable directory. The default is the home directory of the invoking
  user.
- `--allow-outside-root` disables confinement; paths are then taken as given.
- With confinement on, file paths resolve symlinks before the containment check.
  A relative path resolves against the root; an absolute path is taken as given and
  accepted only if it resolves inside the root. A symlink that leaves the root is
  refused. `~` is not expanded: `~/notes.txt` means a file `notes.txt` in a directory
  literally named `~` inside the root.
- A path error quotes the requested path rather than the resolved one.
- There is no list of paths the file tools will not touch: `--fs-root /` puts the
  whole disk in scope, dotfiles included.
- `read` returns the bytes it finds and does not reject binary or non-UTF-8 content.
- `write` and `edit` leave no stray file behind when they fail, and never create a
  directory where a file was expected.
- `bash` is not confined by the root.

## 5. Streamable HTTP

### 5.1 Endpoints

The server listens on `--host` and `--port` (default `0.0.0.0:9932`). The JSON-RPC
path is `--endpoint` (default `/mcp`; it must start with `/`).

| Request | Meaning |
| --- | --- |
| `POST <endpoint>` | JSON-RPC request or notification |
| `DELETE <endpoint>` | close a session |
| `GET <endpoint>` | `405` with an empty body and `Allow: POST, DELETE` |
| `OPTIONS` | CORS preflight (`204`; `403` if the origin is refused) |
| `GET /health` | JSON description of this instance; behind the token when auth is on |
| `GET /` | HTML dashboard; behind the token when auth is on |
| any other path | `404` |

`GET /health` returns `200` and a JSON object with:

- `root` — the root path
- `policy` — `lenient`, `strict` or `stateless`
- `alias` — the tool alias, or an empty string
- `tools` — the published tool names
- `sessions` — the number of open sessions

`OPTIONS` is never authorized. It answers `204` for an allowed origin, with CORS
preflight headers unless `--no-cors` is set.

### 5.2 Dashboard

`GET /` returns an HTML dashboard describing the running server. The page is
rendered from the server's current state when requested; layout and styling are
free. It is behind the token when authorization is on.

The dashboard shows:

- **Server** — the server version, listen address, endpoint, session policy, root
  and confinement, authorization state, alias, and the number of open sessions.
- **Uptime** — the server start time in UTC and the uptime in seconds and in a
  human-readable form.
- **Tools** — every published tool with its name, description, and the number of
  tool calls naming it since start.
- **Counters** — total recorded requests, failed requests and tool calls.
- **Recent requests** — at most the last 10 completed requests to the MCP endpoint,
  newest first. Each row shows:
  - time (ISO-8601 UTC),
  - HTTP method (`POST` or `DELETE`),
  - JSON-RPC method (or `—`),
  - tool name for `tools/call` (or `—`),
  - client IP address (IPv4 or IPv6, without the port),
  - HTTP status,
  - duration in milliseconds,
  - outcome: `ok`, a JSON-RPC error code, `isError`, or `—` for a non-JSON-RPC
    fault.

The dashboard also shows the endpoint URL, a link to `/health`, and a curl example
for `initialize`.

The recorded requests are completed `POST` and `DELETE` requests to the MCP
endpoint, including requests rejected by origin, authorization, session or protocol
rules.
`OPTIONS`, `GET /`, `GET /health` and `GET <endpoint>` are not recorded.

A request is a **tool call** when it is a recorded `tools/call` request whose
`name` is a published tool, whether it succeeds or fails. A **failed request** is a
recorded request with an HTTP status of `400` or higher, a JSON-RPC error, or a
tool result with `isError: true`. Uptime, the history and the counters reset on
restart.

### 5.3 Sessions

On HTTP, the server issues an opaque session id in the `Mcp-Session-Id` response
header on `initialize` (unless `stateless`). Clients send it on later requests in
the same header. Session ids are not persisted.

| Policy | Behavior |
| --- | --- |
| `lenient` (default) | Requests without `Mcp-Session-Id` are served as they arrive. On a request other than `initialize`, a supplied id must name an open session, otherwise `404` with the plain-text body `unknown session`. `notifications/initialized` marks the session but does not gate requests. |
| `strict` | Requests without an id are `400` with the plain-text body `session required`, except `initialize` and `ping`. On a request other than `initialize`, a request with an id is `400` with the plain-text body `session is not initialized` until `notifications/initialized` marks the session; `ping` and `notifications/initialized` are allowed. After that, requests are served. |
| `stateless` | No session is issued or kept. `Mcp-Session-Id` is ignored. `DELETE` is `405` with an empty body and `Allow: POST`. |

- `DELETE` closes a session: `204` with an empty body. An id this server did not
  issue is `404` with the plain-text body `unknown session`; a `DELETE` without an
  id is `400` with the plain-text body `session required`.
- The session policy gates JSON-RPC requests; `DELETE` closes a session by id
  whether or not the session was initialized.
- In `lenient` and `strict`, an id that names no open session is `404` with the
  plain-text body `unknown session`.
- Sessions never expire and are never capped: `initialize` adds one and only
  `DELETE` removes it. A restart loses all sessions.
- A notification with an unknown session id is `404` with the plain-text body
  `unknown session`; a notification that is accepted answers `202` with an empty
  body. In `strict`, `notifications/initialized` without a session id is `400` with
  the plain-text body `session required`.

### 5.4 Request checks and status codes

The server does not require a particular `Content-Type` or `Accept` header; a
request body is parsed as JSON. A body that is not valid JSON is `400` with the
plain-text body `invalid JSON`.

JSON-RPC replies are JSON objects at `200`. Other responses carry a plain-text
message, except `202`, `204` and `405`, which carry an empty body.

- A JSON-RPC reply at `200`: `{"jsonrpc":"2.0","id":...,"error":{"code":...,"message":"..."}}`
  or `{"jsonrpc":"2.0","id":...,"result":...}`.
- An HTTP fault at a non-2xx status carries a plain-text message.

| Status | When | Body |
| --- | --- | --- |
| `200` | every JSON-RPC reply, result or error | JSON-RPC object |
| `202` | a notification was accepted | empty |
| `204` | a session was closed by `DELETE`; a CORS preflight | empty |
| `400` | invalid JSON; `session required`; `session is not initialized` | plain text |
| `401` | the token is missing or wrong | `unauthorized`; `WWW-Authenticate: Bearer` |
| `403` | the origin is refused | `origin not allowed` |
| `404` | an unknown session; an unknown path | `unknown session` for the session |
| `405` | `GET <endpoint>`; `DELETE` in `stateless`; another unsupported method | empty for the first two, with `Allow` |
| `500` | an internal error | plain text |

### 5.5 Authorization

Authorization is off by default. `--require-token` requires a bearer token.

- Token sources: `--token-env NAME` reads `$NAME`; with no source flag the variable
  is `$GGMCP_TOKEN`; `--token-file PATH` reads the whole file; `--token-stdin` reads
  the first line of stdin. Leading and trailing whitespace is stripped from the
  token. Exactly one source is used. No flag takes a token as its value.
- The token source is read and validated at start up when `--require-token` is set
  or when any token source flag is given. A missing, unreadable or empty token
  source is a start-up error (exit `2`). A token source flag does not enable
  authorization when `--require-token` is off.
- The token is read once at start up.
- HTTP requests send `Authorization: Bearer <token>`. A matching token in the query
  string under `token` or `access_token` is also accepted. A missing or wrong token
  is `401`.
- A `401` carries `WWW-Authenticate: Bearer` and the plain-text body `unauthorized`.
- The endpoint, `/health` and `/` are protected. `OPTIONS` is never authorized.
- Origin refusal is checked before authorization.
- Authorization is enforced on HTTP requests.

### 5.6 Origins and CORS

CORS is on by default and any origin is accepted.

- When CORS is on and a request carries an `Origin` that is allowed, responses carry
  `Access-Control-Allow-Origin` (`*` when any origin is allowed, otherwise the
  requesting origin), `Access-Control-Expose-Headers: Mcp-Session-Id`, and
  `Vary: Origin` when the origin is echoed.
- A CORS preflight answers `204` with `Access-Control-Allow-Methods: POST, GET,
  DELETE, OPTIONS`, `Access-Control-Allow-Headers` naming the default headers
  (`Content-Type`, `Accept`, `Authorization`, `Mcp-Session-Id`) plus any requested
  headers, and `Access-Control-Max-Age: 86400`.
- `--allow-origin ORIGIN` restricts the allowed origins; `*` means any origin. It is
  repeatable and accepts comma-separated origins; trailing slashes are stripped.
- `--strict-origin` also accepts the origin implied by the request's `Host` header
  (`http://<Host>`). If no `--allow-origin` is given, only the Host origin is
  accepted. Requests without an `Origin` header are accepted.
- A refused origin is `403` with the plain-text body `origin not allowed` and no
  CORS headers.
- `--no-cors` sends no CORS headers; the preflight still answers `204`, and the
  origin policy is still enforced.
- A `401` response carries the CORS headers when CORS is on.

## 6. Command line and process

`ggmcp [flag ...]`

| Flag | Default | Meaning |
| --- | --- | --- |
| `-h`, `--help` | | print usage with every flag and default, exit `0` |
| `--version` | | print `ggmcp <version>`, exit `0` |
| `--quiet` | off | suppress the start-up banner |
| `--host HOST` | `0.0.0.0` | bind address |
| `--port N` | `9932` | bind port, 1–65535 |
| `--endpoint PATH` | `/mcp` | JSON-RPC path; must start with `/` |
| `--session-policy P` | `lenient` | `lenient`, `strict` or `stateless` |
| `--instructions TEXT` | none | `initialize` instructions |
| `--alias ALIAS` | `mcp` | tool prefix; empty for none |
| `--no-file-tools` | off | drop `read`, `write`, `edit` |
| `--no-bash` | off | drop `bash` |
| `--fs-root PATH` | `$HOME` | file-tool root; an existing, readable directory |
| `--allow-outside-root` | off | drop confinement |
| `--require-token` | off | require a bearer token |
| `--token-env NAME` | `GGMCP_TOKEN` | read the token from `$NAME` |
| `--token-file PATH` | | read the token from a file |
| `--token-stdin` | off | read the token from the first line of stdin |
| `--allow-origin ORIGIN` | | allowed origin; repeatable; `*` means any |
| `--strict-origin` | off | also accept the Host origin |
| `--no-cors` | off | send no CORS headers |

- A bad flag or value, an unusable root, a missing or unusable token source, or a
  port already in use prints `ggmcp: <problem>` to stderr and exits `2`.
- Unless `--quiet`, start up prints the effective configuration: the listen address
  and endpoint, file-tools and bash availability, session policy, root,
  authorization source, alias, instructions and published tools.
- `SIGINT` and `SIGTERM` stop the server and exit `0`; `SIGPIPE` is ignored, so a
  client that hangs up does not terminate the server. On Windows, Ctrl-C and the
  console close, logoff and shutdown events have the same effect.
- One instance per port: a second `ggmcp` on a port already serving fails to bind and
  exits `2`.

## 7. Not implemented

- SSE streams and server-originated messages, and `Last-Event-ID` resumption.
- TLS in the server; put a TLS terminator in front of it for anything off the box.
- JSON-RPC batching: a JSON array is `-32600 invalid request`.
- Resources and prompts beyond the empty lists in §2.7.
- Sampling, elicitation, roots and logging.
- Session persistence, expiry or caps.

## 8. Conformance checklist

An implementation should demonstrate at least:

- `GET /health` (root, policy, alias, tools, sessions) and the dashboard;
  `GET /mcp` is `405`; an unknown path is `404`.
- The dashboard shows uptime, published tools with call counts, counters, and the
  last 10 completed requests with time, method, tool, IP, status, duration and
  outcome; rows are newest first, include rejected `POST`/`DELETE` requests,
  exclude `OPTIONS`, `/`, `/health` and `GET <endpoint>`, and history and counters
  reset on restart.
- `initialize`, the session id it issues, the negotiated version, `serverInfo`, and
  `instructions` with and without the flag; a second `initialize` on a live session
  is rejected; a non-default `--endpoint` is advertised on the dashboard.
- Requests before the handshake: `lenient` serves them, `strict` refuses them until
  `notifications/initialized` (except `ping`), and `stateless` keeps no sessions.
- `tools/list` names and order, and `tools/call` agreeing on every name; the alias
  in its default, custom and empty forms; the disabled-tool flags; unknown bare and
  prefixed names; tool failures versus `-32602`.
- `ping`, an unknown method, a batched array, a broken body (`400`), and empty
  `resources/list` and `prompts/list`.
- `DELETE`: `204` for an open session, `404` for an unknown session, `400` without
  an id, and `405` in `stateless`.
- Command-line validation, `--help`, `--version`, the start-up banner and `--quiet`,
  and a second instance on a serving port.
- File tools against a temporary root: read whole and by line, write and append,
  edit all-or-nothing and `replace`, a path outside the root quoting the requested
  path, `~` taken as a directory, binary reads, and a write under a file that leaves
  no directory behind.
- `bash` exit codes, timeout, and the platform shell.
- CORS preflight and headers, `--allow-origin`, `--strict-origin`, requests without
  an origin, `--no-cors` (preflight still `204`), and a refused origin carrying no
  CORS headers.
- Bearer tokens from each source, the `401` challenge, a token in the query string,
  the dashboard behind the token, the preflight never authorized, and an
  unauthorized `initialize` creating no session.
- `SIGINT` and `SIGTERM`, and a client that hangs up mid-request.
