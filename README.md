# ggmcp

Model Context Protocol server in C++17. Streamable HTTP, tools only.
The full contract is in [`docs/spec.md`](docs/spec.md).

## Build

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

The binary is `build/ggmcp`. The tests start the real binary and drive it over
sockets.

## Run

```sh
ggmcp                                           # 0.0.0.0:9932, endpoint /mcp, root $HOME
ggmcp --help                                    # every flag, with its default
ggmcp --port 9090 --fs-root ~/work --session-policy strict
ggmcp --alias studio                            # studio-bash, studio-echo, studio-read, ...
ggmcp --instructions "This ggmcp on my_machine"
GG_TOKEN=$(openssl rand -hex 32) ggmcp --require-token --token-env GG_TOKEN
```

Open `http://localhost:9932/` for an HTML dashboard with uptime, tools, counters
and the last 10 requests.

## Tools

| Tool | Arguments | Result |
| --- | --- | --- |
| `hello` | `name?`, `loud?` | `Hello, <name>!` |
| `echo` | `message` | the message back |
| `utc_now` | none | ISO-8601 UTC time and epoch milliseconds |
| `whoami` | none | root, confinement, peer, transport, session |
| `read` | `path`, `offset?`, `limit?` | file bytes, selected by line |
| `write` | `path`, `content`, `append?` | atomic replace or append |
| `edit` | `path`, `edits[]` | all edits apply, or none |
| `bash` | `command`, `timeout?` | `/bin/sh -c` (`cmd.exe /c` on Windows), stdout, stderr, exit code |

Names reach the wire as `mcp-<tool>`; `--alias ''` publishes the bare names.
`--no-file-tools` drops `read`, `write` and `edit`; `--no-bash` drops `bash`.

## curl

```sh
H='-H Content-Type:application/json -H Accept:application/json'
U=localhost:9932/mcp

curl -s localhost:9932/health                       # root, policy, alias, tools, sessions

curl -s $U $H -i -d '{"jsonrpc":"2.0","id":1,"method":"initialize",
  "params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"curl","version":"0"}}}'
# Mcp-Session-Id: 1c81478c6b701deb00000001f529580747ab844e

S='Mcp-Session-Id: 1c81478c6b701deb00000001f529580747ab844e'
curl -s $U $H -H "$S" -d '{"jsonrpc":"2.0","id":2,"method":"tools/list"}'
curl -s $U $H -H "$S" -d '{"jsonrpc":"2.0","id":3,"method":"tools/call",
  "params":{"name":"mcp-echo","arguments":{"message":"hi"}}}'
# {"id":3,"jsonrpc":"2.0","result":{"content":[{"text":"hi","type":"text"}],"isError":false}}
```

Notifications take `202` with an empty body; JSON-RPC errors still take `200`.
HTTP faults are plain text, except `405`, which is empty: `401` token, `403`
origin, `404` unknown session, `400` invalid body or session policy.

## Guard rails

```sh
ggmcp --fs-root ~/projects              # confine read/write/edit (default: $HOME)
ggmcp --fs-root /                       # the whole disk is then in scope, dotfiles too
ggmcp --allow-outside-root              # confinement off, the path is taken as given
ggmcp --no-file-tools --no-bash         # hello, echo, utc_now, whoami only
```

`read`, `write` and `edit` resolve symlinks and stay inside `--fs-root`. That is a
boundary, not a sandbox: `bash` runs anything the server user can run, and there is
no list of paths the file tools will not touch.

## Authorization and browsers

```sh
ggmcp --require-token --token-file ~/.config/ggmcp/token
curl -si localhost:9932/health | head -1             # 401 until a token is sent
```

CORS is on by default and any origin is allowed. `--allow-origin` restricts the
allowed origins (`*` means any); `--strict-origin` also accepts the Host origin;
`--no-cors` sends no CORS headers and turns the preflight into a plain `204`.

Nothing is behind a token until `--require-token`. Never pass a token as a flag.

## Not implemented

SSE, server-originated messages, TLS, JSON-RPC batching, resources, prompts,
sampling, elicitation, roots and logging. See the specification for details.
