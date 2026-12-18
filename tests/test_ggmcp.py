#!/usr/bin/env python3
import argparse
import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

OMIT = object()


def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def find_binary():
    if len(sys.argv) > 1 and sys.argv[1] == "--binary" and len(sys.argv) > 2:
        return sys.argv[2]
    env = os.environ.get("GGMCP_BINARY")
    if env:
        return env
    candidates = [
        os.path.join("build", "ggmcp"),
        os.path.join("build", "ggmcp.exe"),
        os.path.join("..", "build", "ggmcp"),
        os.path.join("..", "build", "ggmcp.exe"),
    ]
    for path in candidates:
        if os.path.exists(path):
            return os.path.abspath(path)
    return os.path.abspath("build/ggmcp")


BINARY = None


def header_values(headers, name):
    return [v for (k, v) in headers if k.lower() == name.lower()]


def header_one(headers, name):
    values = header_values(headers, name)
    return values[0] if values else None


def http_request(port, method, path, body=None, headers=None, timeout=10):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    try:
        if isinstance(body, str):
            body = body.encode("utf-8")
        conn.request(method, path, body=body, headers=headers or {})
        resp = conn.getresponse()
        data = resp.read()
        return resp.status, resp.getheaders(), data
    finally:
        conn.close()


def post_json(port, obj, sid=None, path="/mcp", extra_headers=None, raw=None, method="POST"):
    headers = {"Content-Type": "application/json", "Accept": "application/json"}
    if sid:
        headers["Mcp-Session-Id"] = sid
    if extra_headers:
        headers.update(extra_headers)
    body = raw if raw is not None else json.dumps(obj)
    status, hdrs, data = http_request(port, method, path, body=body, headers=headers)
    parsed = None
    try:
        parsed = json.loads(data.decode("utf-8"))
    except Exception:
        parsed = None
    return status, hdrs, data, parsed


def rpc(port, method, params=OMIT, id=1, sid=None, path="/mcp", extra_headers=None):
    msg = {"jsonrpc": "2.0", "method": method}
    if id is not OMIT:
        msg["id"] = id
    if params is not OMIT:
        msg["params"] = params
    return post_json(port, msg, sid=sid, path=path, extra_headers=extra_headers)


def initialize(port, version="2025-06-18", path="/mcp", extra_headers=None, id=1):
    params = {
        "protocolVersion": version,
        "capabilities": {},
        "clientInfo": {"name": "test", "version": "0"},
    }
    status, hdrs, data, parsed = rpc(port, "initialize", params=params, id=id, path=path,
                                     extra_headers=extra_headers)
    return status, hdrs, parsed, header_one(hdrs, "Mcp-Session-Id")


def call_tool(port, name, arguments=OMIT, sid=None, id=1, extra_headers=None):
    params = {"name": name}
    if arguments is not OMIT:
        params["arguments"] = arguments
    status, hdrs, data, parsed = rpc(port, "tools/call", params=params, id=id, sid=sid,
                                     extra_headers=extra_headers)
    return parsed


def tool_result(parsed):
    return parsed["result"]["content"][0]["text"], parsed["result"]["isError"]


def dashboard_value(html, label):
    pattern = re.escape(label) + r"</th><td>([^<]*)</td>"
    m = re.search(pattern, html)
    return m.group(1) if m else None


class ServerProcess:
    def __init__(self, root=None, args=None, quiet=True, port=None, env=None,
                 stdin_data=None, extra_cmd=None):
        self.root = root or tempfile.mkdtemp(prefix="ggmcp-test-")
        self.owns_root = root is None
        self.port = port or free_port()
        self.args = args or []
        cmd = [BINARY, "--host", "127.0.0.1", "--port", str(self.port), "--fs-root", self.root]
        if quiet:
            cmd.append("--quiet")
        if extra_cmd:
            cmd = [BINARY] + extra_cmd
        cmd.extend(self.args)
        self.cmd = cmd
        full_env = os.environ.copy()
        if env:
            full_env.update(env)
        stdin = subprocess.PIPE if stdin_data is not None else subprocess.DEVNULL
        self.proc = subprocess.Popen(cmd, stdin=stdin, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, env=full_env)
        if stdin_data is not None:
            self.proc.stdin.write(stdin_data.encode("utf-8"))
            self.proc.stdin.close()
        self.stdout = None
        self.stderr = None
        self.rc = None
        self._stopped = False
        if extra_cmd is None:
            self.wait_ready()

    def wait_ready(self):
        deadline = time.time() + 10
        while time.time() < deadline:
            if self.proc.poll() is not None:
                out, err = self.proc.communicate()
                raise RuntimeError("server exited early: %s %s" % (out, err))
            try:
                s = socket.create_connection(("127.0.0.1", self.port), timeout=0.5)
                s.close()
                return self
            except OSError:
                time.sleep(0.02)
        self.stop()
        raise RuntimeError("server did not become ready: %s" % (self.stderr,))

    def stop(self, sig=None):
        if self._stopped:
            return self.rc
        if self.proc.poll() is None:
            if os.name == "nt":
                self.proc.terminate()
            else:
                self.proc.send_signal(sig if sig is not None else signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.rc = self.proc.returncode
        self.stdout, self.stderr = self.proc.communicate(timeout=5)
        self._stopped = True
        return self.rc

    def cleanup(self):
        if not self._stopped:
            self.stop()
        if self.owns_root:
            shutil.rmtree(self.root, ignore_errors=True)

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.cleanup()


class CliTests(unittest.TestCase):
    def run_cli(self, args, timeout=5, input_data=None):
        return subprocess.run([BINARY] + args, capture_output=True, timeout=timeout,
                              input=input_data)

    def test_help_and_version(self):
        res = self.run_cli(["--help"])
        self.assertEqual(res.returncode, 0)
        text = res.stdout.decode()
        for flag in ["-h", "--help", "--version", "--quiet", "--host", "--port", "--endpoint",
                     "--session-policy", "--instructions", "--alias", "--no-file-tools",
                     "--no-bash", "--fs-root", "--allow-outside-root", "--require-token",
                     "--token-env", "--token-file", "--token-stdin", "--allow-origin",
                     "--strict-origin", "--no-cors"]:
            self.assertIn(flag, text)
        for default in ["0.0.0.0", "9932", "/mcp", "lenient", "mcp", "GGMCP_TOKEN", "$HOME"]:
            self.assertIn(default, text)
        res = self.run_cli(["--version"])
        self.assertEqual(res.returncode, 0)
        self.assertTrue(res.stdout.decode().startswith("ggmcp "))

    def test_bad_flags_exit_2(self):
        bad_cases = [
            ["--bogus"],
            ["--port", "0"],
            ["--port", "65536"],
            ["--port", "abc"],
            ["--endpoint", "mcp"],
            ["--session-policy", "loose"],
            ["--fs-root", "/definitely/not/here/ggmcp"],
            ["--host", ""],
            ["--allow-origin", ""],
            ["--require-token", "--token-env", "GGMCP_NO_SUCH_VAR_XYZ"],
            ["--require-token", "--token-file", "/definitely/not/here/token"],
            ["--token-file", "/definitely/not/here/token"],
            ["--token-env", "A", "--token-file", "B"],
            ["--require-token=1"],
            ["--token-stdin=1"],
            ["positional"],
        ]
        for args in bad_cases:
            res = self.run_cli(args)
            self.assertEqual(res.returncode, 2, "args=%r stderr=%r" % (args, res.stderr))
            self.assertTrue(res.stderr.decode().startswith("ggmcp: "), "args=%r" % (args,))

    def test_banner_and_quiet(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            srv = ServerProcess(root=root, quiet=False, args=["--alias", "studio",
                                                              "--instructions", "hello there"])
            srv.stop()
            out = srv.stdout.decode()
            for needle in ["listen", "endpoint", "session policy", "root", "authorization",
                           "alias", "instructions", "tools", "studio-hello", "hello there"]:
                self.assertIn(needle, out)
            srv.cleanup()
            srv = ServerProcess(root=root, quiet=True)
            srv.stop()
            self.assertEqual(srv.stdout.decode().strip(), "")
            srv.cleanup()
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_second_instance_port_in_use(self):
        with ServerProcess() as srv:
            res = subprocess.run([BINARY, "--quiet", "--host", "127.0.0.1", "--port",
                                  str(srv.port), "--fs-root", srv.root],
                                 capture_output=True, timeout=5)
            self.assertEqual(res.returncode, 2)
            self.assertTrue(res.stderr.decode().startswith("ggmcp: "))
            status, hdrs, data = http_request(srv.port, "GET", "/health")
            self.assertEqual(status, 200)

    @unittest.skipIf(os.name == "nt", "POSIX signals")
    def test_signals(self):
        for sig in (signal.SIGINT, signal.SIGTERM):
            srv = ServerProcess()
            rc = srv.stop(sig=sig)
            srv.cleanup()
            self.assertEqual(rc, 0)

    def test_token_sources_and_startup(self):
        token = "secret-token-123"
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, env={"MY_TOKEN": token},
                               args=["--require-token", "--token-env", "MY_TOKEN"]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(status, 401)
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Authorization": "Bearer " + token})
                self.assertEqual(status, 200)
            token_file = os.path.join(root, "token.txt")
            with open(token_file, "w") as f:
                f.write("  " + token + "\n")
            with ServerProcess(root=root, args=["--require-token", "--token-file", token_file]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Authorization": "Bearer " + token})
                self.assertEqual(status, 200)
            with ServerProcess(root=root, args=["--token-file", token_file]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(status, 200)
            with ServerProcess(root=root, args=["--require-token", "--token-stdin"],
                               stdin_data=token + "\n") as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Authorization": "Bearer " + token})
                self.assertEqual(status, 200)
            empty_file = os.path.join(root, "empty.txt")
            open(empty_file, "w").close()
            for args in [["--require-token", "--token-file", empty_file],
                         ["--require-token", "--token-stdin"]]:
                res = self.run_cli(args, input_data=b"")
                self.assertEqual(res.returncode, 2, args)
        finally:
            shutil.rmtree(root, ignore_errors=True)


class ProtocolTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = ServerProcess()

    @classmethod
    def tearDownClass(cls):
        cls.srv.cleanup()

    @property
    def port(self):
        return self.srv.port

    def test_initialize_sessions_and_instructions(self):
        status, hdrs, parsed, sid = initialize(self.port)
        self.assertEqual(status, 200)
        self.assertIsNotNone(sid)
        self.assertEqual(len(sid), 40)
        result = parsed["result"]
        self.assertEqual(result["protocolVersion"], "2025-06-18")
        self.assertEqual(result["capabilities"], {"tools": {}})
        self.assertEqual(result["serverInfo"]["name"], "ggmcp")
        self.assertEqual(result["serverInfo"]["title"], "ggmcp")
        self.assertTrue(result["serverInfo"]["version"])
        self.assertNotIn("instructions", result)
        status, hdrs, parsed, _ = initialize(self.port, version="2024-11-05")
        self.assertEqual(parsed["result"]["protocolVersion"], "2024-11-05")
        status, hdrs, parsed, _ = initialize(self.port, version="2025-03-26")
        self.assertEqual(parsed["result"]["protocolVersion"], "2025-03-26")
        status, hdrs, parsed, _ = initialize(self.port, version="1999-01-01")
        self.assertEqual(parsed["result"]["protocolVersion"], "2025-06-18")
        status, hdrs, parsed, sid = initialize(self.port)
        status, hdrs, parsed, _ = initialize(self.port, extra_headers={"Mcp-Session-Id": sid})
        self.assertEqual(status, 200)
        self.assertEqual(parsed["error"]["code"], -32600)
        status, hdrs, data, parsed = rpc(self.port, "initialize",
                                         params={"protocolVersion": "2025-06-18"},
                                         extra_headers={"Mcp-Session-Id": "nope"})
        self.assertEqual(status, 404)
        self.assertEqual(data, b"unknown session")
        status, hdrs, data, parsed = rpc(self.port, "initialize", params={"protocolVersion": 5})
        self.assertEqual(parsed["error"]["code"], -32602)
        status, hdrs, data, parsed = rpc(self.port, "initialize", params=[])
        self.assertEqual(parsed["error"]["code"], -32602)
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, args=["--instructions", "be nice"]) as s2:
                status, hdrs, parsed, _ = initialize(s2.port)
                self.assertEqual(parsed["result"]["instructions"], "be nice")
            with ServerProcess(root=root, args=["--instructions", ""]) as s2:
                status, hdrs, parsed, _ = initialize(s2.port)
                self.assertNotIn("instructions", parsed["result"])
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_ping_and_jsonrpc_errors(self):
        status, hdrs, data, parsed = rpc(self.port, "ping")
        self.assertEqual(status, 200)
        self.assertEqual(parsed["result"], {})
        status, hdrs, data, parsed = rpc(self.port, "ping", params={})
        self.assertEqual(parsed["result"], {})
        status, hdrs, data, parsed = rpc(self.port, "ping", params=[])
        self.assertEqual(parsed["result"], {})
        for params in [None, "x", 1]:
            status, hdrs, data, parsed = rpc(self.port, "ping", params=params)
            self.assertEqual(parsed["error"]["code"], -32602, params)
        status, hdrs, data, parsed = rpc(self.port, "no/such/method")
        self.assertEqual(status, 200)
        self.assertEqual(parsed["error"]["code"], -32601)
        status, hdrs, data, parsed = post_json(self.port, [])
        self.assertEqual(status, 200)
        self.assertEqual(parsed["error"]["code"], -32600)
        for body in ["{}", '{"jsonrpc":"1.0","method":"ping","id":1}',
                     '{"jsonrpc":"2.0","id":1}',
                     '{"jsonrpc":"2.0","method":5,"id":1}',
                     '{"jsonrpc":"2.0","method":"ping","id":true}',
                     '{"jsonrpc":"2.0","method":"ping","id":[]}',
                     '"hello"', "42"]:
            status, hdrs, data, parsed = post_json(self.port, None, raw=body)
            self.assertEqual(status, 200, body)
            self.assertEqual(parsed["error"]["code"], -32600, body)
        status, hdrs, data, parsed = post_json(self.port, None, raw="{broken")
        self.assertEqual(status, 400)
        self.assertEqual(data, b"invalid JSON")
        for method, expected in [("resources/list", "resources"), ("prompts/list", "prompts")]:
            status, hdrs, data, parsed = rpc(self.port, method)
            self.assertEqual(parsed["result"], {expected: []})
            status, hdrs, data, parsed = rpc(self.port, method, params=[])
            self.assertEqual(parsed["error"]["code"], -32602)
            status, hdrs, data, parsed = rpc(self.port, method, params=None)
            self.assertEqual(parsed["error"]["code"], -32602)

    def test_notifications(self):
        status, hdrs, parsed, sid = initialize(self.port)
        status, hdrs, data, parsed = rpc(self.port, "notifications/initialized", id=OMIT, sid=sid)
        self.assertEqual(status, 202)
        self.assertEqual(data, b"")
        status, hdrs, data, parsed = rpc(self.port, "notifications/initialized", id=OMIT)
        self.assertEqual(status, 202)
        status, hdrs, data, parsed = rpc(self.port, "notifications/initialized", id=OMIT,
                                         sid="missing")
        self.assertEqual(status, 404)
        self.assertEqual(data, b"unknown session")
        status, hdrs, data, parsed = rpc(self.port, "ping", id=OMIT)
        self.assertEqual(status, 202)
        self.assertEqual(data, b"")

    def test_tools_list_order_and_calls(self):
        status, hdrs, data, parsed = rpc(self.port, "tools/list")
        names = [t["name"] for t in parsed["result"]["tools"]]
        self.assertEqual(names, ["mcp-hello", "mcp-echo", "mcp-utc_now", "mcp-whoami",
                                 "mcp-read", "mcp-write", "mcp-edit", "mcp-bash"])
        for tool in parsed["result"]["tools"]:
            self.assertTrue(tool["description"])
            self.assertIsInstance(tool["inputSchema"], dict)
            self.assertEqual(tool["inputSchema"]["type"], "object")
            self.assertIn("properties", tool["inputSchema"])
        status, hdrs, data, parsed = rpc(self.port, "tools/list", params=[])
        self.assertEqual(parsed["error"]["code"], -32602)
        status, hdrs, data, parsed = rpc(self.port, "tools/list", params=None)
        self.assertEqual(parsed["error"]["code"], -32602)

        parsed = call_tool(self.port, "mcp-hello")
        self.assertEqual(tool_result(parsed), ("Hello, world!", False))
        parsed = call_tool(self.port, "mcp-hello", {"name": "Bob", "loud": True})
        self.assertEqual(tool_result(parsed), ("HELLO, BOB!", False))
        parsed = call_tool(self.port, "mcp-echo", {"message": "hi"})
        self.assertEqual(tool_result(parsed), ("hi", False))
        parsed = call_tool(self.port, "mcp-utc_now")
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertRegex(text, r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}Z \(epoch_ms=\d+ millis\)$")
        parsed = call_tool(self.port, "mcp-whoami")
        text, err = tool_result(parsed)
        self.assertFalse(err)
        for needle in ["root:", "confinement: on", "peer:", "transport: streamable-http", "session: none"]:
            self.assertIn(needle, text)
        status, hdrs, parsed, sid = initialize(self.port)
        parsed = call_tool(self.port, "mcp-whoami", sid=sid)
        text, err = tool_result(parsed)
        self.assertIn("session: " + sid, text)
        parsed = call_tool(self.port, "hello")
        self.assertEqual(parsed["error"]["code"], -32602)
        self.assertIn("mcp-", parsed["error"]["message"])
        parsed = call_tool(self.port, "mcp-nope")
        self.assertEqual(parsed["error"]["code"], -32602)
        self.assertIn("mcp-", parsed["error"]["message"])

    def test_tool_argument_validation(self):
        cases = [
            ("mcp-echo", {}, -32602),
            ("mcp-echo", {"message": 5}, -32602),
            ("mcp-hello", {"name": 5}, -32602),
            ("mcp-hello", {"loud": "yes"}, -32602),
            ("mcp-read", {}, -32602),
            ("mcp-read", {"path": "x", "offset": "1"}, -32602),
            ("mcp-read", {"path": "x", "limit": 1.5}, -32602),
            ("mcp-write", {"path": "x"}, -32602),
            ("mcp-write", {"content": "x"}, -32602),
            ("mcp-edit", {"path": "x", "edits": "no"}, -32602),
            ("mcp-edit", {"path": "x", "edits": [{"oldText": "a"}]}, -32602),
            ("mcp-edit", {"path": "x", "edits": [{"oldText": "a", "newText": "b", "replace": 1}]}, -32602),
            ("mcp-bash", {}, -32602),
            ("mcp-bash", {"command": "true", "timeout": "1"}, -32602),
        ]
        for name, args, code in cases:
            parsed = call_tool(self.port, name, args)
            self.assertEqual(parsed["error"]["code"], code, (name, args))
        status, hdrs, data, parsed = rpc(self.port, "tools/call", params={"arguments": {}})
        self.assertEqual(parsed["error"]["code"], -32602)
        status, hdrs, data, parsed = rpc(self.port, "tools/call", params={"name": "mcp-echo",
                                                                         "arguments": []})
        self.assertEqual(parsed["error"]["code"], -32602)
        status, hdrs, data, parsed = rpc(self.port, "tools/call", params={"name": "mcp-echo",
                                                                         "arguments": None})
        self.assertEqual(parsed["error"]["code"], -32602)
        parsed = call_tool(self.port, "mcp-bash", {"command": "true", "timeout": 0})
        self.assertEqual(parsed["result"]["isError"], True)
        parsed = call_tool(self.port, "mcp-bash", {"command": "true", "timeout": -1})
        self.assertEqual(parsed["result"]["isError"], True)
        parsed = call_tool(self.port, "mcp-read", {"path": "nope", "offset": 0})
        self.assertEqual(parsed["result"]["isError"], True)
        parsed = call_tool(self.port, "mcp-read", {"path": "nope", "limit": -1})
        self.assertEqual(parsed["result"]["isError"], True)
        parsed = call_tool(self.port, "mcp-edit", {"path": "nope", "edits": []})
        self.assertEqual(parsed["result"]["isError"], True)


class ToolVariantTests(unittest.TestCase):
    def test_alias_variants_and_disabled_tools(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, args=["--alias", "studio"]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                names = [t["name"] for t in parsed["result"]["tools"]]
                self.assertEqual(names[0], "studio-hello")
                self.assertIn("studio-bash", names)
                self.assertNotIn("mcp-hello", names)
                parsed = call_tool(srv.port, "studio-echo", {"message": "ok"})
                self.assertEqual(tool_result(parsed), ("ok", False))
                parsed = call_tool(srv.port, "echo", {"message": "ok"})
                self.assertEqual(parsed["error"]["code"], -32602)
                self.assertIn("studio-", parsed["error"]["message"])
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                health = json.loads(data)
                self.assertEqual(health["alias"], "studio")
            with ServerProcess(root=root, args=["--alias", ""]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                names = [t["name"] for t in parsed["result"]["tools"]]
                self.assertEqual(names[0], "hello")
                self.assertIn("bash", names)
                parsed = call_tool(srv.port, "echo", {"message": "ok"})
                self.assertEqual(tool_result(parsed), ("ok", False))
                parsed = call_tool(srv.port, "nope")
                self.assertEqual(parsed["error"]["code"], -32602)
                self.assertIn("''", parsed["error"]["message"])
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(json.loads(data)["alias"], "")
            with ServerProcess(root=root, args=["--no-file-tools"]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                names = [t["name"] for t in parsed["result"]["tools"]]
                self.assertEqual(names, ["mcp-hello", "mcp-echo", "mcp-utc_now", "mcp-whoami",
                                         "mcp-bash"])
                parsed = call_tool(srv.port, "mcp-read", {"path": "x"})
                self.assertEqual(parsed["error"]["code"], -32602)
            with ServerProcess(root=root, args=["--no-bash"]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                names = [t["name"] for t in parsed["result"]["tools"]]
                self.assertEqual(names, ["mcp-hello", "mcp-echo", "mcp-utc_now", "mcp-whoami",
                                         "mcp-read", "mcp-write", "mcp-edit"])
                parsed = call_tool(srv.port, "mcp-bash", {"command": "true"})
                self.assertEqual(parsed["error"]["code"], -32602)
            with ServerProcess(root=root, args=["--no-file-tools", "--no-bash"]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                names = [t["name"] for t in parsed["result"]["tools"]]
                self.assertEqual(names, ["mcp-hello", "mcp-echo", "mcp-utc_now", "mcp-whoami"])
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_session_policies(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                self.assertEqual(status, 200)
                self.assertIn("tools", parsed["result"])
                status, hdrs, data, parsed = rpc(srv.port, "tools/list", sid="nope")
                self.assertEqual(status, 404)
                self.assertEqual(data, b"unknown session")
                status, hdrs, data, parsed = rpc(srv.port, "ping", sid="nope")
                self.assertEqual(status, 404)
                status, hdrs, parsed, sid = initialize(srv.port)
                sid = header_one(hdrs, "Mcp-Session-Id")
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(json.loads(data)["sessions"], 1)
                status, hdrs, data = http_request(srv.port, "DELETE", "/mcp")
                self.assertEqual(status, 400)
                self.assertEqual(data, b"session required")
                status, hdrs, data = http_request(srv.port, "DELETE", "/mcp",
                                                  headers={"Mcp-Session-Id": "nope"})
                self.assertEqual(status, 404)
                self.assertEqual(data, b"unknown session")
                status, hdrs, data = http_request(srv.port, "DELETE", "/mcp",
                                                  headers={"Mcp-Session-Id": sid})
                self.assertEqual(status, 204)
                self.assertEqual(data, b"")
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(json.loads(data)["sessions"], 0)
                status, hdrs, data, parsed = rpc(srv.port, "ping", sid=sid)
                self.assertEqual(status, 404)

            with ServerProcess(root=root, args=["--session-policy", "strict"]) as srv:
                status, hdrs, data, parsed = rpc(srv.port, "tools/list")
                self.assertEqual(status, 400)
                self.assertEqual(data, b"session required")
                status, hdrs, data, parsed = rpc(srv.port, "ping")
                self.assertEqual(status, 200)
                self.assertEqual(parsed["result"], {})
                status, hdrs, data, parsed = rpc(srv.port, "notifications/initialized", id=OMIT)
                self.assertEqual(status, 400)
                self.assertEqual(data, b"session required")
                status, hdrs, parsed, sid = initialize(srv.port)
                self.assertEqual(status, 200)
                status, hdrs, data, parsed = rpc(srv.port, "tools/list", sid=sid)
                self.assertEqual(status, 400)
                self.assertEqual(data, b"session is not initialized")
                status, hdrs, data, parsed = rpc(srv.port, "ping", sid=sid)
                self.assertEqual(status, 200)
                status, hdrs, data, parsed = rpc(srv.port, "notifications/initialized", id=OMIT,
                                                 sid=sid)
                self.assertEqual(status, 202)
                status, hdrs, data, parsed = rpc(srv.port, "tools/list", sid=sid)
                self.assertEqual(status, 200)
                status, hdrs, parsed, _ = initialize(srv.port,
                                                     extra_headers={"Mcp-Session-Id": sid})
                self.assertEqual(parsed["error"]["code"], -32600)
                status, hdrs, data, parsed = rpc(srv.port, "initialize",
                                                 params={"protocolVersion": "2025-06-18"},
                                                 extra_headers={"Mcp-Session-Id": "nope"})
                self.assertEqual(status, 404)
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(json.loads(data)["sessions"], 1)

            with ServerProcess(root=root, args=["--session-policy", "stateless"]) as srv:
                status, hdrs, parsed, sid = initialize(srv.port)
                self.assertEqual(status, 200)
                self.assertIsNone(sid)
                status, hdrs, data, parsed = rpc(srv.port, "tools/list",
                                                 extra_headers={"Mcp-Session-Id": "random"})
                self.assertEqual(status, 200)
                status, hdrs, data, parsed = rpc(srv.port, "ping", id=OMIT)
                self.assertEqual(status, 202)
                status, hdrs, data = http_request(srv.port, "DELETE", "/mcp",
                                                  headers={"Mcp-Session-Id": "random"})
                self.assertEqual(status, 405)
                self.assertEqual(data, b"")
                self.assertEqual(header_one(hdrs, "Allow"), "POST")
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                health = json.loads(data)
                self.assertEqual(health["sessions"], 0)
        finally:
            shutil.rmtree(root, ignore_errors=True)


class FileToolsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = tempfile.mkdtemp(prefix="ggmcp-test-root-")
        cls.parent = tempfile.mkdtemp(prefix="ggmcp-test-parent-")
        cls.srv = ServerProcess(root=cls.root)

    @classmethod
    def tearDownClass(cls):
        cls.srv.cleanup()
        shutil.rmtree(cls.root, ignore_errors=True)
        shutil.rmtree(cls.parent, ignore_errors=True)

    @property
    def port(self):
        return self.srv.port

    def test_read_write_append(self):
        parsed = call_tool(self.port, "mcp-write", {"path": "dir/a.txt", "content": "one\ntwo\nthree\n"})
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertIn("wrote", text)
        self.assertIn("14", text)
        self.assertIn("dir/a.txt", text)
        parsed = call_tool(self.port, "mcp-read", {"path": "dir/a.txt"})
        self.assertEqual(tool_result(parsed), ("one\ntwo\nthree\n", False))
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt", "offset": 2, "limit": 1}))[0], "two\n")
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt", "offset": 1, "limit": 0}))[0], "")
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt", "offset": 10}))[0], "")
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt", "offset": 3}))[0], "three\n")
        parsed = call_tool(self.port, "mcp-write", {"path": "dir/a.txt", "content": "four\n", "append": True})
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertIn("appended", text)
        self.assertIn("5", text)
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt"}))[0], "one\ntwo\nthree\nfour\n")
        parsed = call_tool(self.port, "mcp-write", {"path": "dir/a.txt", "content": "X"})
        self.assertFalse(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/a.txt"}))[0], "X")
        parsed = call_tool(self.port, "mcp-write", {"path": "dir/new.txt", "content": "", "append": True})
        self.assertFalse(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "dir/new.txt"}))[0], "")

    def test_read_errors_and_binary(self):
        parsed = call_tool(self.port, "mcp-read", {"path": "missing.txt"})
        text, err = tool_result(parsed)
        self.assertTrue(err)
        self.assertIn("missing.txt", text)
        os.makedirs(os.path.join(self.root, "subdir"), exist_ok=True)
        parsed = call_tool(self.port, "mcp-read", {"path": "subdir"})
        self.assertTrue(tool_result(parsed)[1])
        path = os.path.join(self.root, "binary.bin")
        with open(path, "wb") as f:
            f.write(b"abc\x00def\n\xff\xfe\n")
        status, hdrs, data, parsed = call_tool_raw(self.port, "mcp-read", {"path": "binary.bin"})
        self.assertEqual(status, 200)
        self.assertIn(b"abc", data)
        self.assertIn(b"\\u0000", data)
        self.assertIn(b"\xff\xfe", data)
        with open(os.path.join(self.root, "ascii.bin"), "wb") as f:
            f.write(b"abc\x00def")
        parsed = call_tool(self.port, "mcp-read", {"path": "ascii.bin"})
        self.assertEqual(tool_result(parsed), ("abc\x00def", False))

    def test_edit(self):
        call_tool(self.port, "mcp-write", {"path": "edit.txt", "content": "foo bar foo\n"})
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "foo", "newText": "baz"}]})
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertIn("1 edit", text)
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "edit.txt"}))[0], "baz bar foo\n")
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "foo", "newText": "x", "replace": True}]})
        self.assertFalse(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "edit.txt"}))[0], "baz bar x\n")
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt", "edits": []})
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertIn("0 edits", text)
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "baz", "newText": "B"}]})
        self.assertFalse(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "edit.txt"}))[0], "B bar x\n")
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "B", "newText": "C"},
                                                             {"oldText": "missing", "newText": "D"}]})
        self.assertTrue(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "edit.txt"}))[0], "B bar x\n")
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "", "newText": "X"}]})
        self.assertTrue(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "edit.txt"}))[0], "B bar x\n")
        parsed = call_tool(self.port, "mcp-edit", {"path": "edit.txt",
                                                   "edits": [{"oldText": "B", "newText": "C"}]})
        self.assertFalse(tool_result(parsed)[1])

    def test_confinement_and_tilde(self):
        outside = os.path.join(self.parent, "outside.txt")
        with open(outside, "w") as f:
            f.write("outside")
        parsed = call_tool(self.port, "mcp-read", {"path": outside})
        text, err = tool_result(parsed)
        self.assertTrue(err)
        self.assertIn(outside, text)
        parsed = call_tool(self.port, "mcp-read", {"path": "../outside.txt"})
        self.assertTrue(tool_result(parsed)[1])
        link = os.path.join(self.root, "escape-link")
        try:
            os.symlink(outside, link)
        except OSError:
            link = None
        if link:
            parsed = call_tool(self.port, "mcp-read", {"path": "escape-link"})
            text, err = tool_result(parsed)
            self.assertTrue(err)
            self.assertIn("escape-link", text)
        inside = os.path.join(self.root, "inside.txt")
        with open(inside, "w") as f:
            f.write("inside")
        inside_link = os.path.join(self.root, "inside-link")
        try:
            os.symlink(inside, inside_link)
            parsed = call_tool(self.port, "mcp-read", {"path": "inside-link"})
            self.assertEqual(tool_result(parsed), ("inside", False))
        except OSError:
            pass
        parsed = call_tool(self.port, "mcp-write", {"path": "~/notes.txt", "content": "tilde"})
        self.assertFalse(tool_result(parsed)[1])
        self.assertTrue(os.path.isdir(os.path.join(self.root, "~")))
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "~/notes.txt"}))[0], "tilde")
        parsed = call_tool(self.port, "mcp-write", {"path": inside, "content": "abs"})
        self.assertFalse(tool_result(parsed)[1])
        self.assertEqual(tool_result(call_tool(self.port, "mcp-read", {"path": "inside.txt"}))[0], "abs")
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, args=["--allow-outside-root"]) as srv:
                parsed = call_tool(srv.port, "mcp-read", {"path": outside})
                self.assertEqual(tool_result(parsed), ("outside", False))
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_write_failure_and_no_stray_files(self):
        call_tool(self.port, "mcp-write", {"path": "blocker", "content": "file"})
        parsed = call_tool(self.port, "mcp-write", {"path": "blocker/sub/file.txt", "content": "x"})
        self.assertTrue(tool_result(parsed)[1])
        self.assertFalse(os.path.exists(os.path.join(self.root, "blocker", "sub")))
        os.makedirs(os.path.join(self.root, "adir"), exist_ok=True)
        parsed = call_tool(self.port, "mcp-write", {"path": "adir", "content": "x"})
        self.assertTrue(tool_result(parsed)[1])
        entries = os.listdir(self.root)
        self.assertFalse(any(e.startswith(".ggmcp-tmp") for e in entries))
        parsed = call_tool(self.port, "mcp-write", {"path": "new/deep/file.txt", "content": "x"})
        self.assertFalse(tool_result(parsed)[1])
        self.assertTrue(os.path.isfile(os.path.join(self.root, "new/deep/file.txt")))
        status, hdrs, data = http_request(self.port, "GET", "/health")
        self.assertEqual(json.loads(data)["root"], self.root)

    def test_root_slash(self):
        if os.name == "nt":
            self.skipTest("POSIX root path")
        with ServerProcess(args=["--fs-root", "/"]) as srv:
            target = "/etc/hosts" if os.path.exists("/etc/hosts") else "/etc/passwd"
            parsed = call_tool(srv.port, "mcp-read", {"path": target})
            self.assertFalse(tool_result(parsed)[1])
            self.assertTrue(tool_result(parsed)[0])


def call_tool_raw(port, name, arguments):
    msg = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
           "params": {"name": name, "arguments": arguments}}
    return post_json(port, msg)


class BashTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = ServerProcess()

    @classmethod
    def tearDownClass(cls):
        cls.srv.cleanup()

    @property
    def port(self):
        return self.srv.port

    def test_bash_exit_output_and_errors(self):
        if os.name == "nt":
            command_ok = "echo out & echo err 1>&2"
            command_fail = "echo out & echo err 1>&2 & exit /b 3"
            command_slow = "ping -n 5 127.0.0.1 > nul"
        else:
            command_ok = "printf 'out'; printf 'err' >&2"
            command_fail = "printf 'out'; printf 'err' >&2; exit 3"
            command_slow = "sleep 5"
        parsed = call_tool(self.port, "mcp-bash", {"command": command_ok})
        text, err = tool_result(parsed)
        self.assertFalse(err)
        self.assertIn("exit code: 0", text)
        self.assertIn("timed out: false", text)
        self.assertIn("out", text)
        self.assertIn("err", text)
        parsed = call_tool(self.port, "mcp-bash", {"command": command_fail})
        text, err = tool_result(parsed)
        self.assertTrue(err)
        self.assertIn("exit code: 3", text)
        self.assertIn("out", text)
        self.assertIn("err", text)
        start = time.time()
        parsed = call_tool(self.port, "mcp-bash", {"command": command_slow, "timeout": 0.2})
        elapsed = time.time() - start
        text, err = tool_result(parsed)
        self.assertTrue(err)
        self.assertIn("exit code: 124", text)
        self.assertIn("timed out: true", text)
        self.assertLess(elapsed, 4.0)
        parsed = call_tool(self.port, "mcp-bash", {"command": "exit 0", "timeout": 100000})
        self.assertFalse(tool_result(parsed)[1])

    def test_bash_not_confined(self):
        outside_dir = tempfile.mkdtemp(prefix="ggmcp-test-bash-")
        try:
            outside = os.path.join(outside_dir, "outside.txt")
            with open(outside, "w") as f:
                f.write("secret")
            if os.name == "nt":
                command = "type " + outside
            else:
                command = "cat " + outside
            parsed = call_tool(self.port, "mcp-bash", {"command": command})
            text, err = tool_result(parsed)
            self.assertFalse(err)
            self.assertIn("secret", text)
        finally:
            shutil.rmtree(outside_dir, ignore_errors=True)


class HttpTests(unittest.TestCase):
    def test_health_dashboard_and_recording(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, args=["--alias", "studio", "--endpoint", "/rpc",
                                                "--instructions", "hello",
                                                "--allow-origin", "http://allowed"]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(status, 200)
                health = json.loads(data)
                self.assertEqual(health["root"], root)
                self.assertEqual(health["policy"], "lenient")
                self.assertEqual(health["alias"], "studio")
                self.assertEqual(health["sessions"], 0)
                self.assertIn("studio-echo", health["tools"])
                status, hdrs, data = http_request(srv.port, "GET", "/rpc")
                self.assertEqual(status, 405)
                self.assertEqual(data, b"")
                self.assertEqual(header_one(hdrs, "Allow"), "POST, DELETE")
                status, hdrs, data = http_request(srv.port, "GET", "/nope")
                self.assertEqual(status, 404)

                status, hdrs, parsed, sid = initialize(srv.port, path="/rpc")
                self.assertEqual(status, 200)
                self.assertEqual(parsed["result"]["instructions"], "hello")
                status, hdrs, data, parsed = rpc(srv.port, "tools/call",
                                                 params={"name": "studio-echo",
                                                         "arguments": {"message": "hi"}},
                                                 path="/rpc", sid=sid)
                self.assertEqual(status, 200)
                status, hdrs, data, parsed = rpc(srv.port, "tools/call",
                                                 params={"name": "studio-nope"}, path="/rpc", sid=sid)
                self.assertEqual(parsed["error"]["code"], -32602)
                status, hdrs, data, parsed = rpc(srv.port, "tools/call",
                                                 params={"name": "studio-bash",
                                                         "arguments": {"command": "exit 2"}},
                                                 path="/rpc", sid=sid)
                self.assertTrue(parsed["result"]["isError"])
                status, hdrs, data, parsed = post_json(srv.port, None, path="/rpc", raw="{bad")
                self.assertEqual(status, 400)
                status, hdrs, data = http_request(srv.port, "DELETE", "/rpc",
                                                  headers={"Mcp-Session-Id": "unknown"})
                self.assertEqual(status, 404)
                # Not recorded
                http_request(srv.port, "OPTIONS", "/rpc", headers={"Origin": "http://x"})
                http_request(srv.port, "GET", "/rpc")
                http_request(srv.port, "GET", "/")
                http_request(srv.port, "GET", "/health")
                # Recorded and rejected by origin
                http_request(srv.port, "POST", "/rpc", body="{}",
                             headers={"Content-Type": "application/json",
                                      "Origin": "http://evil"})

                status, hdrs, data = http_request(srv.port, "GET", "/")
                self.assertEqual(status, 200)
                html = data.decode("utf-8")
                for needle in ["Server", "Uptime", "Tools", "Counters", "Recent requests",
                               "/rpc", "studio", root, "/health", "initialize", "curl"]:
                    self.assertIn(needle, html)
                self.assertEqual(dashboard_value(html, "Total recorded requests"), "7")
                self.assertEqual(dashboard_value(html, "Failed requests"), "5")
                self.assertEqual(dashboard_value(html, "Tool calls"), "2")
                recent = html.split("Recent requests", 1)[1].split("Curl example", 1)[0]
                rows = re.findall(r"<tr><td>", recent)
                self.assertEqual(len(rows), 7)
                # Newest first: origin-refused POST should be the first row.
                first_row = recent.split("<tr><td>", 1)[1].split("</tr>", 1)[0]
                self.assertIn("403", first_row)
                self.assertIn("—", first_row)
                # Tool counts in Tools table
                self.assertRegex(html, r"studio-echo</td><td>[^<]*</td><td>1</td>")
                self.assertRegex(html, r"studio-bash</td><td>[^<]*</td><td>1</td>")
                self.assertRegex(html, r"studio-nope</td>")
                # Restart resets history and counters
            with ServerProcess(root=root, args=["--alias", "studio", "--endpoint", "/rpc"]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/")
                html = data.decode("utf-8")
                self.assertEqual(dashboard_value(html, "Total recorded requests"), "0")
                self.assertEqual(dashboard_value(html, "Failed requests"), "0")
                self.assertEqual(dashboard_value(html, "Tool calls"), "0")
                recent = html.split("Recent requests", 1)[1].split("Curl example", 1)[0]
                self.assertEqual(len(re.findall(r"<tr><td>", recent)), 0)
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_cors(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root) as srv:
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp", headers={
                    "Origin": "http://example.com",
                    "Access-Control-Request-Headers": "X-Custom, Content-Type",
                })
                self.assertEqual(status, 204)
                self.assertEqual(data, b"")
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), "*")
                self.assertEqual(header_one(hdrs, "Access-Control-Expose-Headers"), "Mcp-Session-Id")
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Methods"),
                                 "POST, GET, DELETE, OPTIONS")
                allow_headers = header_one(hdrs, "Access-Control-Allow-Headers")
                for name in ["Content-Type", "Accept", "Authorization", "Mcp-Session-Id", "X-Custom"]:
                    self.assertIn(name, allow_headers)
                self.assertEqual(header_one(hdrs, "Access-Control-Max-Age"), "86400")
                status, hdrs, data, parsed = rpc(srv.port, "ping",
                                                 extra_headers={"Origin": "http://example.com"})
                self.assertEqual(status, 200)
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), "*")
                self.assertEqual(header_one(hdrs, "Access-Control-Expose-Headers"), "Mcp-Session-Id")
                status, hdrs, data, parsed = rpc(srv.port, "ping")
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Origin"))

            with ServerProcess(root=root, args=["--allow-origin", "http://a/, http://b",
                                                "--allow-origin", "http://c"]) as srv:
                for origin in ["http://a", "http://b", "http://c"]:
                    status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                      headers={"Origin": origin})
                    self.assertEqual(status, 204)
                    self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), origin)
                    self.assertEqual(header_one(hdrs, "Vary"), "Origin")
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": "http://evil"})
                self.assertEqual(status, 403)
                self.assertEqual(data, b"origin not allowed")
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Origin"))
                status, hdrs, data, parsed = rpc(srv.port, "ping",
                                                 extra_headers={"Origin": "http://evil"})
                self.assertEqual(status, 403)
                self.assertEqual(data, b"origin not allowed")
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Origin"))

            with ServerProcess(root=root, args=["--strict-origin"]) as srv:
                host_origin = "http://127.0.0.1:%d" % srv.port
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": host_origin})
                self.assertEqual(status, 204)
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), host_origin)
                self.assertEqual(header_one(hdrs, "Vary"), "Origin")
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": "http://evil"})
                self.assertEqual(status, 403)
                status, hdrs, data, parsed = rpc(srv.port, "ping")
                self.assertEqual(status, 200)

            with ServerProcess(root=root, args=["--no-cors", "--allow-origin", "http://a"]) as srv:
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": "http://a"})
                self.assertEqual(status, 204)
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Origin"))
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Methods"))
                status, hdrs, data, parsed = rpc(srv.port, "ping",
                                                 extra_headers={"Origin": "http://a"})
                self.assertEqual(status, 200)
                self.assertIsNone(header_one(hdrs, "Access-Control-Allow-Origin"))
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": "http://evil"})
                self.assertEqual(status, 403)
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_auth(self):
        token = "tok-abc-123"
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            env = {"GGMCP_TOKEN": token}
            with ServerProcess(root=root, env=env, args=["--require-token"]) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(status, 401)
                self.assertEqual(data, b"unauthorized")
                self.assertEqual(header_one(hdrs, "WWW-Authenticate"), "Bearer")
                status, hdrs, data = http_request(srv.port, "GET", "/")
                self.assertEqual(status, 401)
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp",
                                                  headers={"Origin": "http://x"})
                self.assertEqual(status, 204)
                status, hdrs, data = http_request(srv.port, "OPTIONS", "/mcp")
                self.assertEqual(status, 204)
                status, hdrs, parsed, _ = initialize(srv.port)
                self.assertEqual(status, 401)
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Authorization": "Bearer " + token})
                self.assertEqual(status, 200)
                self.assertEqual(json.loads(data)["sessions"], 0)
                status, hdrs, data = http_request(srv.port, "GET", "/health?token=" + token)
                self.assertEqual(status, 200)
                status, hdrs, data = http_request(srv.port, "GET", "/health?access_token=" + token)
                self.assertEqual(status, 200)
                status, hdrs, data = http_request(srv.port, "GET", "/health?token=wrong")
                self.assertEqual(status, 401)
                status, hdrs, data = http_request(srv.port, "GET", "/",
                                                  headers={"Authorization": "Bearer wrong"})
                self.assertEqual(status, 401)
                status, hdrs, data = http_request(srv.port, "GET", "/",
                                                  headers={"Authorization": "Bearer " + token})
                self.assertEqual(status, 200)
                self.assertIn(b"ggmcp", data)
                status, hdrs, data, parsed = post_json(srv.port, {
                    "jsonrpc": "2.0", "id": 1, "method": "ping"}, path="/mcp?token=" + token)
                self.assertEqual(status, 200)
                self.assertEqual(parsed["result"], {})
                status, hdrs, data = http_request(srv.port, "POST", "/mcp?access_token=" + token,
                                                  body=json.dumps({"jsonrpc": "2.0", "id": 1,
                                                                   "method": "ping"}),
                                                  headers={"Content-Type": "application/json"})
                self.assertEqual(status, 200)
                status, hdrs, data = http_request(srv.port, "POST", "/mcp",
                                                  body=json.dumps({"jsonrpc": "2.0", "id": 1,
                                                                   "method": "ping"}),
                                                  headers={"Content-Type": "application/json",
                                                           "Origin": "http://x"})
                self.assertEqual(status, 401)
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), "*")
            with ServerProcess(root=root, args=["--require-token", "--allow-origin", "http://a"],
                               env=env) as srv:
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Origin": "http://evil"})
                self.assertEqual(status, 403)
                self.assertEqual(data, b"origin not allowed")
                status, hdrs, data = http_request(srv.port, "GET", "/health",
                                                  headers={"Origin": "http://a"})
                self.assertEqual(status, 401)
                self.assertEqual(header_one(hdrs, "Access-Control-Allow-Origin"), "http://a")
        finally:
            shutil.rmtree(root, ignore_errors=True)

    def test_client_hangup_and_chunked(self):
        with ServerProcess() as srv:
            s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
            s.sendall(b"POST /mcp HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\n{\"jsonrpc\":")
            s.close()
            time.sleep(0.05)
            status, hdrs, data, parsed = rpc(srv.port, "ping")
            self.assertEqual(status, 200)
            self.assertEqual(parsed["result"], {})
            s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
            s.sendall(b"POST /mcp HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\n{\"jsonrpc\":")
            s.close()
            time.sleep(0.05)
            status, hdrs, data, parsed = rpc(srv.port, "ping")
            self.assertEqual(status, 200)
            # chunked request body
            payload = json.dumps({"jsonrpc": "2.0", "id": 7, "method": "ping"})
            chunk = ("%x\r\n" % len(payload)).encode() + payload.encode() + b"\r\n0\r\n\r\n"
            raw = (b"POST /mcp HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
                   + chunk)
            s = socket.create_connection(("127.0.0.1", srv.port), timeout=5)
            s.sendall(raw)
            data = b""
            while True:
                part = s.recv(4096)
                if not part:
                    break
                data += part
            s.close()
            self.assertIn(b"200 OK", data)
            self.assertIn(b'"result":{}', data)


class DashboardTests(unittest.TestCase):
    def test_health_auth_and_sessions(self):
        root = tempfile.mkdtemp(prefix="ggmcp-test-")
        try:
            with ServerProcess(root=root, args=["--session-policy", "strict"]) as srv:
                status, hdrs, parsed, sid = initialize(srv.port)
                status, hdrs, data = http_request(srv.port, "GET", "/health")
                self.assertEqual(json.loads(data)["sessions"], 1)
                status, hdrs, data = http_request(srv.port, "GET", "/")
                html = data.decode()
                self.assertIn("strict", html)
                self.assertIn("confined", html)
        finally:
            shutil.rmtree(root, ignore_errors=True)


def main():
    global BINARY
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=None)
    parser.add_argument("--unittest-args", nargs="*")
    known, unknown = parser.parse_known_args()
    BINARY = known.binary or find_binary()
    if not os.path.exists(BINARY):
        print("binary not found: %s" % BINARY, file=sys.stderr)
        return 2
    sys.argv = [sys.argv[0]] + unknown
    unittest.main(verbosity=2)


if __name__ == "__main__":
    sys.exit(main())
