#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdlib.h>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

static int g_failures = 0;

static void check(bool cond, const std::string &what) {
  if (!cond) {
    std::cerr << "FAIL: " << what << "\n";
    g_failures++;
  }
}

static void check_eq(const std::string &a, const std::string &b,
                     const std::string &what) {
  if (a != b) {
    std::cerr << "FAIL: " << what << " (got \"" << a << "\", want \"" << b
              << "\")\n";
    g_failures++;
  }
}

#ifdef _WIN32
static std::wstring to_wide(const std::string &s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                              nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0],
                      n);
  return out;
}

static std::wstring win_quote(const std::string &s) {
  std::wstring w = to_wide(s);
  bool need = w.empty();
  for (wchar_t c : w) {
    if (c == L' ' || c == L'\t' || c == L'"') need = true;
  }
  if (!need) return w;
  std::wstring out = L"\"";
  int backslashes = 0;
  for (wchar_t c : w) {
    if (c == L'\\') {
      backslashes++;
    } else if (c == L'"') {
      out.append(static_cast<size_t>(backslashes * 2 + 1), L'\\');
      out += L'"';
      backslashes = 0;
    } else {
      out.append(static_cast<size_t>(backslashes), L'\\');
      backslashes = 0;
      out += c;
    }
  }
  out.append(static_cast<size_t>(backslashes * 2), L'\\');
  out += L'"';
  return out;
}
#endif

struct Child {
#ifdef _WIN32
  HANDLE process = nullptr;
  HANDLE thread = nullptr;
#else
  pid_t pid = -1;
#endif
  bool valid() const {
#ifdef _WIN32
    return process != nullptr;
#else
    return pid > 0;
#endif
  }
};

static Child spawn_child(const std::string &binary,
                         const std::vector<std::string> &args,
                         bool redirect_null) {
  Child c;
#ifdef _WIN32
  std::wstring cmd = win_quote(binary);
  for (const auto &a : args) {
    cmd += L" ";
    cmd += win_quote(a);
  }
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE nul = INVALID_HANDLE_VALUE;
  if (redirect_null) {
    nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0,
                      nullptr);
  }
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  if (nul != INVALID_HANDLE_VALUE) {
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = nul;
    si.hStdError = nul;
  }
  PROCESS_INFORMATION pi{};
  std::wstring mutable_cmd = cmd;
  BOOL ok = CreateProcessW(nullptr, &mutable_cmd[0], nullptr, nullptr,
                           redirect_null ? TRUE : FALSE,
                           redirect_null ? CREATE_NO_WINDOW : 0, nullptr,
                           nullptr, &si, &pi);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!ok) return c;
  c.process = pi.hProcess;
  c.thread = pi.hThread;
  return c;
#else
  pid_t pid = fork();
  if (pid < 0) return c;
  if (pid == 0) {
    if (redirect_null) {
      int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        close(devnull);
      }
    }
    std::vector<std::string> argv_storage;
    argv_storage.push_back(binary);
    for (const auto &a : args) argv_storage.push_back(a);
    std::vector<char *> argv;
    for (auto &s : argv_storage) argv.push_back(&s[0]);
    argv.push_back(nullptr);
    execv(binary.c_str(), argv.data());
    _exit(127);
  }
  c.pid = pid;
  return c;
#endif
}

static bool wait_child(Child &c, int timeout_ms, int &code) {
  if (!c.valid()) return false;
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(timeout_ms);
#ifdef _WIN32
  DWORD ms = static_cast<DWORD>(timeout_ms < 0 ? 0 : timeout_ms);
  DWORD w = WaitForSingleObject(c.process, ms);
  if (w != WAIT_OBJECT_0) return false;
  DWORD ec = 0;
  GetExitCodeProcess(c.process, &ec);
  code = static_cast<int>(ec);
  CloseHandle(c.process);
  CloseHandle(c.thread);
  c.process = nullptr;
  c.thread = nullptr;
  return true;
#else
  for (;;) {
    int status = 0;
    pid_t r = waitpid(c.pid, &status, WNOHANG);
    if (r == c.pid) {
      if (WIFEXITED(status))
        code = WEXITSTATUS(status);
      else if (WIFSIGNALED(status))
        code = 128 + WTERMSIG(status);
      else
        code = 1;
      c.pid = -1;
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
#endif
}

static void stop_child(Child &c) {
  if (!c.valid()) return;
  int code = 0;
  if (!wait_child(c, 0, code)) {
#ifdef _WIN32
    TerminateProcess(c.process, 1);
    WaitForSingleObject(c.process, 2000);
    CloseHandle(c.process);
    CloseHandle(c.thread);
    c.process = nullptr;
    c.thread = nullptr;
#else
    kill(c.pid, SIGTERM);
    if (!wait_child(c, 2000, code)) {
      kill(c.pid, SIGKILL);
      wait_child(c, 2000, code);
    }
#endif
  }
}

static int free_port() {
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    closesocket(s);
    return 0;
  }
  int len = sizeof(addr);
  getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len);
  int port = ntohs(addr.sin_port);
  closesocket(s);
  return port;
#else
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    close(s);
    return 0;
  }
  socklen_t len = sizeof(addr);
  getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len);
  int port = ntohs(addr.sin_port);
  close(s);
  return port;
#endif
}

static std::string unique_suffix() {
  static int counter = 0;
  counter++;
#ifdef _WIN32
  return std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter);
#else
  return std::to_string(static_cast<long long>(getpid())) + "-" +
         std::to_string(counter);
#endif
}

struct Reply {
  int status = -1;
  std::string body;
  httplib::Headers headers;
  bool ok = false;
};

struct Server {
  std::string binary;
  int port = 0;
  fs::path root;
  Child child;
  std::vector<std::string> extra;

  Server(const std::string &bin, const std::vector<std::string> &args = {})
      : binary(bin), extra(args) {}

  ~Server() {
    stop_child(child);
    std::error_code ec;
    if (!root.empty()) fs::remove_all(root, ec);
  }

  bool start() {
    port = free_port();
    if (port == 0) return false;
    root = fs::temp_directory_path() / ("ggmcp-e2e-" + unique_suffix());
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) return false;
    std::vector<std::string> args = {"--host", "127.0.0.1", "--port",
                                     std::to_string(port), "--fs-root",
                                     root.string()};
    for (const auto &a : extra) args.push_back(a);
    child = spawn_child(binary, args, true);
    if (!child.valid()) return false;
    for (int i = 0; i < 200; ++i) {
      httplib::Client cli("127.0.0.1", port);
      cli.set_connection_timeout(1, 0);
      auto res = cli.Get("/health");
      if (res) return true;
      int code = 0;
      if (wait_child(child, 0, code)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  }

  Reply request(const std::string &method, const std::string &path,
                const std::string &body = std::string(),
                const httplib::Headers &headers = {}) {
    Reply r;
    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(5, 0);
    cli.set_read_timeout(10, 0);
    cli.set_write_timeout(10, 0);
    httplib::Result res;
    if (method == "GET") {
      res = cli.Get(path, headers);
    } else if (method == "POST") {
      res = cli.Post(path, headers, body, "application/json");
    } else if (method == "DELETE") {
      res = cli.Delete(path, headers);
    } else if (method == "OPTIONS") {
      res = cli.Options(path, headers);
    }
    if (!res) return r;
    r.ok = true;
    r.status = res->status;
    r.body = res->body;
    r.headers = res->headers;
    return r;
  }

  std::string header(const Reply &r, const std::string &name) const {
    return r.headers.empty() ? std::string() : [&]() {
      auto it = r.headers.find(name);
      return it == r.headers.end() ? std::string() : it->second;
    }();
  }
};

static Reply post_rpc(Server &s, const json &msg,
                      const httplib::Headers &extra = {}) {
  httplib::Headers h = {{"Content-Type", "application/json"},
                        {"Accept", "application/json"}};
  for (const auto &kv : extra) h.insert(kv);
  return s.request("POST", "/mcp", msg.dump(), h);
}

static Reply call_tool(Server &s, const std::string &name, const json &args,
                       const std::string &sid) {
  httplib::Headers h = {{"Content-Type", "application/json"},
                        {"Accept", "application/json"}};
  if (!sid.empty()) h.insert({"Mcp-Session-Id", sid});
  json msg = {{"jsonrpc", "2.0"},
              {"id", 7},
              {"method", "tools/call"},
              {"params", {{"name", name}, {"arguments", args}}}};
  return s.request("POST", "/mcp", msg.dump(), h);
}

static json parse_json(const std::string &s, bool &ok) {
  ok = false;
  try {
    json j = json::parse(s);
    ok = true;
    return j;
  } catch (...) {
    return json();
  }
}

static bool contains(const std::string &haystack, const std::string &needle) {
  return haystack.find(needle) != std::string::npos;
}

static void test_default_server(const std::string &bin) {
  Server s(bin);
  bool started = s.start();
  check(started, "default server starts");
  if (!started) return;

  Reply h = s.request("GET", "/health");
  bool ok = false;
  json hj = parse_json(h.body, ok);
  check(h.status == 200 && ok, "health 200 json");
  check(hj["policy"] == "lenient", "health policy lenient");
  check(hj["alias"] == "mcp", "health alias mcp");
  check(hj["sessions"] == 0, "health sessions 0");
  check(hj["tools"].is_array() && hj["tools"].size() == 8,
        "health tools count 8");
  check(contains(hj["tools"].dump(), "mcp-echo"), "health tools mcp-echo");
  check(contains(s.header(h, "Access-Control-Allow-Origin"), "*"),
        "health CORS wildcard");

  Reply idx = s.request("GET", "/");
  check(idx.status == 200 && contains(idx.body, "/mcp") &&
            contains(idx.body, "<html"),
        "index page");

  Reply getmcp = s.request("GET", "/mcp");
  check(getmcp.status == 405 && getmcp.body.empty(), "GET /mcp 405");

  Reply ping = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}});
  json pj = parse_json(ping.body, ok);
  check(ping.status == 200 && ok && pj["result"] == json::object(), "ping");

  Reply unk = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "nope"}});
  json uj = parse_json(unk.body, ok);
  check(unk.status == 200 && ok && uj["error"]["code"] == -32601,
        "unknown method -32601");

  Reply batch = post_rpc(s, json::array({json{{"jsonrpc", "2.0"},
                                              {"id", 1},
                                              {"method", "ping"}}}));
  json bj = parse_json(batch.body, ok);
  check(batch.status == 200 && ok && bj["error"]["code"] == -32600,
        "batch -32600");

  Reply broken = s.request("POST", "/mcp", "{bad",
                           {{"Content-Type", "application/json"}});
  check(broken.status == 400, "broken body 400");

  Reply notif = s.request(
      "POST", "/mcp",
      json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump(),
      {{"Content-Type", "application/json"}});
  check(notif.status == 202 && notif.body.empty(), "notification 202 empty");

  Reply init = post_rpc(s, {{"jsonrpc", "2.0"},
                            {"id", 1},
                            {"method", "initialize"},
                            {"params",
                             {{"protocolVersion", "2025-06-18"},
                              {"capabilities", json::object()},
                              {"clientInfo",
                               {{"name", "test"}, {"version", "0"}}}}}});
  json ij = parse_json(init.body, ok);
  check(init.status == 200 && ok, "initialize 200");
  std::string sid = s.header(init, "Mcp-Session-Id");
  check(!sid.empty(), "initialize session id");
  check(ij["result"]["protocolVersion"] == "2025-06-18",
        "protocol version echoed");
  check(ij["result"]["serverInfo"]["name"] == "ggmcp",
        "serverInfo name");
  check(ij["result"]["serverInfo"]["title"] == "ggmcp",
        "serverInfo title");
  check(!ij["result"].contains("instructions"), "no instructions default");

  Reply init2 = post_rpc(s, {{"jsonrpc", "2.0"},
                             {"id", 9},
                             {"method", "initialize"},
                             {"params",
                              {{"protocolVersion", "2025-06-18"},
                               {"capabilities", json::object()},
                               {"clientInfo",
                                {{"name", "test"}, {"version", "0"}}}}}},
                         {{"Mcp-Session-Id", sid}});
  json i2j = parse_json(init2.body, ok);
  check(init2.status == 200 && ok && i2j.contains("error"),
        "second initialize rejected");

  httplib::Headers auth = {{"Content-Type", "application/json"},
                           {"Accept", "application/json"},
                           {"Mcp-Session-Id", sid}};
  Reply tl = s.request(
      "POST", "/mcp",
      json{{"jsonrpc", "2.0"}, {"id", 10}, {"method", "tools/list"}}.dump(),
      auth);
  json tj = parse_json(tl.body, ok);
  check(tl.status == 200 && ok, "tools/list 200");
  std::vector<std::string> names;
  for (const auto &t : tj["result"]["tools"]) names.push_back(t["name"]);
  std::vector<std::string> expected = {"mcp-hello",  "mcp-echo",
                                       "mcp-utc_now", "mcp-whoami",
                                       "mcp-read",    "mcp-write",
                                       "mcp-edit",    "mcp-bash"};
  check(names == expected, "tool names default");

  Reply echo = call_tool(s, "mcp-echo", {{"message", "hi"}}, sid);
  json ej = parse_json(echo.body, ok);
  check(ok && ej["result"]["content"][0]["text"] == "hi" &&
            ej["result"]["isError"] == false,
        "echo result");

  Reply hello = call_tool(s, "mcp-hello", json::object(), sid);
  json hlj = parse_json(hello.body, ok);
  check(ok && hlj["result"]["content"][0]["text"] == "Hello, world!",
        "hello default");
  Reply loud = call_tool(s, "mcp-hello", {{"name", "bob"}, {"loud", true}}, sid);
  json llj = parse_json(loud.body, ok);
  check(ok && llj["result"]["content"][0]["text"] == "HELLO, BOB!",
        "hello loud");

  Reply utc = call_tool(s, "mcp-utc_now", json::object(), sid);
  json utj = parse_json(utc.body, ok);
  std::string ut = utj["result"]["content"][0]["text"];
  check(ok && contains(ut, "T") && contains(ut, "epoch_ms"), "utc_now");

  Reply who = call_tool(s, "mcp-whoami", json::object(), sid);
  json whj = parse_json(who.body, ok);
  std::string wh = whj["result"]["content"][0]["text"];
  check(ok && contains(wh, fs::canonical(s.root).string()) &&
            contains(wh, sid),
        "whoami root and session");

  Reply bare = call_tool(s, "echo", {{"message", "hi"}}, sid);
  json brj = parse_json(bare.body, ok);
  check(ok && brj.contains("error") && contains(brj["error"]["message"], "mcp-"),
        "unknown bare tool names prefix");

  Reply rl = s.request(
      "POST", "/mcp",
      json{{"jsonrpc", "2.0"}, {"id", 11}, {"method", "resources/list"}}.dump(),
      auth);
  json rlj = parse_json(rl.body, ok);
  check(ok && rlj["result"] == json{{"resources", json::array()}},
        "resources/list empty");
  Reply pl = s.request(
      "POST", "/mcp",
      json{{"jsonrpc", "2.0"}, {"id", 12}, {"method", "prompts/list"}}.dump(),
      auth);
  json plj = parse_json(pl.body, ok);
  check(ok && plj["result"] == json{{"prompts", json::array()}},
        "prompts/list empty");

  Reply wr = call_tool(s, "mcp-write", {{"path", "a.txt"}, {"content", "one\ntwo\nthree\n"}}, sid);
  json wrj = parse_json(wr.body, ok);
  check(ok && wrj["result"]["isError"] == false, "write ok");
  Reply rd = call_tool(s, "mcp-read", {{"path", "a.txt"}}, sid);
  json rdj = parse_json(rd.body, ok);
  check(ok && rdj["result"]["content"][0]["text"] == "one\ntwo\nthree\n",
        "read whole");
  Reply rds = call_tool(s, "mcp-read", {{"path", "a.txt"}, {"offset", 2}, {"limit", 1}}, sid);
  json rdsj = parse_json(rds.body, ok);
  check(ok && rdsj["result"]["content"][0]["text"] == "two\n", "read slice");
  Reply ap = call_tool(s, "mcp-write", {{"path", "a.txt"}, {"content", "more\n"}, {"append", true}}, sid);
  json apj = parse_json(ap.body, ok);
  check(ok && apj["result"]["isError"] == false, "append ok");
  Reply ed = call_tool(s, "mcp-edit", {{"path", "a.txt"}, {"edits", json::array({{{"oldText", "two"}, {"newText", "TWO"}}})}}, sid);
  json edj = parse_json(ed.body, ok);
  check(ok && edj["result"]["isError"] == false, "edit ok");
  Reply ed2 = call_tool(s, "mcp-edit", {{"path", "a.txt"}, {"edits", json::array({{{"oldText", "one"}, {"newText", "1"}}, {{"oldText", "nope"}, {"newText", "x"}}})}}, sid);
  json ed2j = parse_json(ed2.body, ok);
  check(ok && ed2j["result"]["isError"] == true, "edit all-or-nothing");
  Reply ed3 = call_tool(s, "mcp-edit", {{"path", "a.txt"}, {"edits", json::array({{{"oldText", "e"}, {"newText", "E"}, {"replace", true}}})}}, sid);
  json ed3j = parse_json(ed3.body, ok);
  check(ok && ed3j["result"]["isError"] == false, "edit replace all");

  Reply outside = call_tool(s, "mcp-read", {{"path", "../outside.txt"}}, sid);
  json outj = parse_json(outside.body, ok);
  check(ok && outj["result"]["isError"] == true &&
            contains(outj["result"]["content"][0]["text"], "../outside.txt"),
        "outside root quotes requested");

  std::error_code ec;
  fs::create_directories(s.root / "~", ec);
  Reply tilde = call_tool(s, "mcp-write", {{"path", "~/notes.txt"}, {"content", "tilde"}}, sid);
  json tildej = parse_json(tilde.body, ok);
  check(ok && tildej["result"]["isError"] == false &&
            fs::exists(s.root / "~" / "notes.txt"),
        "tilde literal");

  fs::path binfile = s.root / "bin";
  {
    FILE *f = std::fopen(binfile.string().c_str(), "wb");
    if (f) {
      const char bytes[] = {'\x00', '\xff', '\x80', 'a', 'b', 'c'};
      std::fwrite(bytes, 1, sizeof(bytes), f);
      std::fclose(f);
    }
  }
  Reply binr = call_tool(s, "mcp-read", {{"path", "bin"}}, sid);
  json binj = parse_json(binr.body, ok);
  check(ok && binj["result"]["isError"] == false &&
            contains(binj["result"]["content"][0]["text"], "abc"),
        "binary read");

  Reply underfile = call_tool(s, "mcp-write", {{"path", "a.txt/sub/x"}, {"content", "x"}}, sid);
  json ufj = parse_json(underfile.body, ok);
  check(ok && ufj["result"]["isError"] == true, "write under file fails");
  check(!fs::exists(s.root / "a.txt" / "sub"), "no directory made under file");

  Reply bash = call_tool(s, "mcp-bash", {{"command", "echo hi; echo err >&2"}}, sid);
  json bashj = parse_json(bash.body, ok);
  std::string bt = bashj["result"]["content"][0]["text"];
  check(ok && bashj["result"]["isError"] == false && contains(bt, "hi") &&
            contains(bt, "err"),
        "bash success");
  Reply b3 = call_tool(s, "mcp-bash", {{"command", "exit 3"}}, sid);
  json b3j = parse_json(b3.body, ok);
  check(ok && b3j["result"]["isError"] == true &&
            contains(b3j["result"]["content"][0]["text"], "3"),
        "bash nonzero");
#ifdef _WIN32
  Reply bto = call_tool(s, "mcp-bash", {{"command", "ping -n 5 127.0.0.1 >nul"}, {"timeout", 0.3}}, sid);
#else
  Reply bto = call_tool(s, "mcp-bash", {{"command", "sleep 3"}, {"timeout", 0.3}}, sid);
#endif
  json btoj = parse_json(bto.body, ok);
  check(ok && btoj["result"]["isError"] == true &&
            contains(btoj["result"]["content"][0]["text"], "timed out"),
        "bash timeout");

  Reply del = s.request("DELETE", "/mcp", "", {{"Mcp-Session-Id", sid}});
  check(del.status == 204, "delete session 204");
  Reply after = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 13}, {"method", "ping"}},
                         {{"Mcp-Session-Id", sid}});
  check(after.status == 404, "deleted session 404");
}

static void test_policies(const std::string &bin) {
  {
    Server s(bin, {"--session-policy", "strict"});
    bool started = s.start();
    check(started, "strict server starts");
    if (started) {
      Reply pre = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
      check(pre.status == 400, "strict pre-handshake 400");
      Reply ping = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "ping"}});
      check(ping.status == 200, "strict ping allowed");
      Reply init = post_rpc(s, {{"jsonrpc", "2.0"},
                                {"id", 1},
                                {"method", "initialize"},
                                {"params",
                                 {{"protocolVersion", "2025-06-18"},
                                  {"capabilities", json::object()},
                                  {"clientInfo", {{"name", "t"}, {"version", "0"}}}}}});
      std::string sid = s.header(init, "Mcp-Session-Id");
      check(init.status == 200 && !sid.empty(), "strict init");
      Reply tl0 = s.request("POST", "/mcp",
                            json{{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/list"}}.dump(),
                            {{"Content-Type", "application/json"}, {"Mcp-Session-Id", sid}});
      check(tl0.status == 400, "strict before initialized notification 400");
      Reply notif = s.request("POST", "/mcp",
                              json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump(),
                              {{"Content-Type", "application/json"}, {"Mcp-Session-Id", sid}});
      check(notif.status == 202, "strict initialized notification");
      Reply tl = s.request("POST", "/mcp",
                           json{{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/list"}}.dump(),
                           {{"Content-Type", "application/json"}, {"Mcp-Session-Id", sid}});
      check(tl.status == 200, "strict tools/list after handshake");
      Reply bogus = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "ping"}},
                             {{"Mcp-Session-Id", "bogus"}});
      check(bogus.status == 404, "strict unknown session 404");
    }
  }
  {
    Server s(bin, {"--session-policy", "stateless"});
    bool started = s.start();
    check(started, "stateless server starts");
    if (started) {
      Reply init = post_rpc(s, {{"jsonrpc", "2.0"},
                                {"id", 1},
                                {"method", "initialize"},
                                {"params",
                                 {{"protocolVersion", "2025-06-18"},
                                  {"capabilities", json::object()},
                                  {"clientInfo", {{"name", "t"}, {"version", "0"}}}}}});
      check(init.status == 200 && s.header(init, "Mcp-Session-Id").empty(),
            "stateless no session id");
      Reply tl = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
      check(tl.status == 200, "stateless tools/list");
      Reply bogus = post_rpc(s, {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "ping"}},
                             {{"Mcp-Session-Id", "bogus"}});
      check(bogus.status == 200, "stateless ignores session id");
      Reply del = s.request("DELETE", "/mcp", "", {{"Mcp-Session-Id", "bogus"}});
      check(del.status == 405, "stateless delete 405");
      Reply h = s.request("GET", "/health");
      bool ok = false;
      json hj = parse_json(h.body, ok);
      check(ok && hj["sessions"] == 0, "stateless sessions 0");
    }
  }
}

static void test_alias_and_endpoint(const std::string &bin) {
  {
    Server s(bin, {"--alias", "studio", "--instructions", "hello instr",
                   "--endpoint", "/rpc", "--no-file-tools", "--no-bash"});
    bool started = s.start();
    check(started, "alias server starts");
    if (started) {
      Reply init = s.request(
          "POST", "/rpc",
          json{{"jsonrpc", "2.0"},
               {"id", 1},
               {"method", "initialize"},
               {"params",
                {{"protocolVersion", "2025-06-18"},
                 {"capabilities", json::object()},
                 {"clientInfo", {{"name", "t"}, {"version", "0"}}}}}}
              .dump(),
          {{"Content-Type", "application/json"}});
      bool ok = false;
      json ij = parse_json(init.body, ok);
      check(init.status == 200 && ok &&
                ij["result"]["instructions"] == "hello instr",
            "instructions flag");
      Reply h = s.request("GET", "/health");
      json hj = parse_json(h.body, ok);
      check(ok && hj["alias"] == "studio" && hj["tools"].size() == 4,
            "alias tools");
      Reply idx = s.request("GET", "/");
      check(idx.status == 200 && contains(idx.body, "/rpc") &&
                !contains(idx.body, "/mcp"),
            "index custom endpoint");
      Reply old = s.request("GET", "/mcp");
      check(old.status == 404, "old endpoint 404");
      Reply bare = s.request(
          "POST", "/rpc",
          json{{"jsonrpc", "2.0"},
               {"id", 2},
               {"method", "tools/call"},
               {"params", {{"name", "bash"}, {"arguments", {{"command", "true"}}}}}}
              .dump(),
          {{"Content-Type", "application/json"}});
      json brj = parse_json(bare.body, ok);
      check(ok && brj.contains("error") &&
                contains(brj["error"]["message"], "studio-"),
            "alias unknown bare prefix");
    }
  }
  {
    Server s(bin, {"--alias", ""});
    bool started = s.start();
    check(started, "empty alias server starts");
    if (started) {
      Reply h = s.request("GET", "/health");
      bool ok = false;
      json hj = parse_json(h.body, ok);
      check(ok && hj["alias"] == "" && contains(hj["tools"].dump(), "echo"),
            "empty alias health");
      Reply pref = s.request(
          "POST", "/mcp",
          json{{"jsonrpc", "2.0"},
               {"id", 3},
               {"method", "tools/call"},
               {"params", {{"name", "mcp-echo"}, {"arguments", {{"message", "x"}}}}}}
              .dump(),
          {{"Content-Type", "application/json"}});
      json pj = parse_json(pref.body, ok);
      check(ok && pj.contains("error") &&
                contains(pj["error"]["message"], "bare"),
            "empty alias unknown prefixed");
      Reply bare = s.request(
          "POST", "/mcp",
          json{{"jsonrpc", "2.0"},
               {"id", 4},
               {"method", "tools/call"},
               {"params", {{"name", "echo"}, {"arguments", {{"message", "x"}}}}}}
              .dump(),
          {{"Content-Type", "application/json"}});
      json bj = parse_json(bare.body, ok);
      check(ok && bj["result"]["content"][0]["text"] == "x",
            "empty alias echo");
    }
  }
}

static void test_origin_and_cors(const std::string &bin) {
  {
    Server s(bin);
    if (!s.start()) {
      check(false, "cors server starts");
      return;
    }
    Reply pre = s.request("OPTIONS", "/mcp", "",
                          {{"Origin", "http://evil.example"},
                           {"Access-Control-Request-Method", "POST"},
                           {"Access-Control-Request-Headers", "Content-Type, Mcp-Session-Id"}});
    check(pre.status == 204 && contains(s.header(pre, "Access-Control-Allow-Origin"), "*") &&
              contains(s.header(pre, "Access-Control-Allow-Methods"), "POST") &&
              contains(s.header(pre, "Access-Control-Allow-Headers"), "Mcp-Session-Id"),
          "preflight default");
    Reply post = s.request("POST", "/mcp",
                           json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}}.dump(),
                           {{"Content-Type", "application/json"}, {"Origin", "http://evil.example"}});
    check(post.status == 200 && contains(s.header(post, "Access-Control-Allow-Origin"), "*"),
          "default any origin");
  }
  {
    Server s(bin, {"--allow-origin", "http://localhost:3000"});
    if (!s.start()) {
      check(false, "allow-origin server starts");
      return;
    }
    Reply good = s.request("GET", "/health", "", {{"Origin", "http://localhost:3000"}});
    check(good.status == 200 &&
              s.header(good, "Access-Control-Allow-Origin") == "http://localhost:3000",
          "allowed origin echoed");
    Reply bad = s.request("GET", "/health", "", {{"Origin", "http://evil.example"}});
    check(bad.status == 403, "disallowed origin 403");
    Reply pre = s.request("OPTIONS", "/mcp", "",
                          {{"Origin", "http://evil.example"},
                           {"Access-Control-Request-Method", "POST"}});
    check(pre.status == 403, "disallowed preflight 403");
  }
  {
    Server s(bin, {"--strict-origin"});
    if (!s.start()) {
      check(false, "strict-origin server starts");
      return;
    }
    std::string origin = "http://127.0.0.1:" + std::to_string(s.port);
    Reply good = s.request("GET", "/health", "", {{"Origin", origin}});
    check(good.status == 200 && s.header(good, "Access-Control-Allow-Origin") == origin,
          "strict host origin allowed");
    Reply bad = s.request("GET", "/health", "", {{"Origin", "http://evil.example"}});
    check(bad.status == 403, "strict evil 403");
    Reply no_origin = s.request("GET", "/health");
    check(no_origin.status == 200, "strict no origin allowed");
  }
  {
    Server s(bin, {"--no-cors"});
    if (!s.start()) {
      check(false, "no-cors server starts");
      return;
    }
    Reply pre = s.request("OPTIONS", "/mcp", "",
                          {{"Origin", "http://evil.example"},
                           {"Access-Control-Request-Method", "POST"}});
    check(pre.status == 204 &&
              pre.headers.find("Access-Control-Allow-Origin") == pre.headers.end(),
          "no-cors preflight headers absent");
    Reply h = s.request("GET", "/health", "", {{"Origin", "http://evil.example"}});
    check(h.status == 200 &&
              h.headers.find("Access-Control-Allow-Origin") == h.headers.end(),
          "no-cors normal absent");
  }
}

static void set_env_var(const char *name, const char *value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

static void test_auth(const std::string &bin) {
  {
    Server s(bin, {"--require-token", "--token-env", "GG_TEST_TOKEN"});
    set_env_var("GG_TEST_TOKEN", "secret123");
    bool started = s.start();
    if (!started) {
      check(false, "auth server starts");
      return;
    }
    Reply h = s.request("GET", "/health");
    check(h.status == 401 && contains(s.header(h, "WWW-Authenticate"), "Bearer"),
          "401 challenge");
    Reply wrong = s.request("GET", "/health", "", {{"Authorization", "Bearer wrong"}});
    check(wrong.status == 401, "wrong token 401");
    Reply right = s.request("GET", "/health", "", {{"Authorization", "Bearer secret123"}});
    check(right.status == 200, "bearer token ok");
    Reply query = s.request("GET", "/health?token=secret123");
    check(query.status == 200, "query token ok");
    Reply idx = s.request("GET", "/");
    check(idx.status == 401, "index behind token");
    Reply pre = s.request("OPTIONS", "/mcp", "",
                          {{"Origin", "http://x"}, {"Access-Control-Request-Method", "POST"}});
    check(pre.status == 204, "preflight no auth");
    Reply init = s.request(
        "POST", "/mcp",
        json{{"jsonrpc", "2.0"},
             {"id", 1},
             {"method", "initialize"},
             {"params",
              {{"protocolVersion", "2025-06-18"},
               {"capabilities", json::object()},
               {"clientInfo", {{"name", "t"}, {"version", "0"}}}}}}
            .dump(),
        {{"Content-Type", "application/json"}});
    check(init.status == 401, "unauthorized POST 401");
    Reply h2 = s.request("GET", "/health", "", {{"Authorization", "Bearer secret123"}});
    bool ok = false;
    json hj = parse_json(h2.body, ok);
    check(ok && hj["sessions"] == 0, "no session on unauthorized init");
    Reply init2 = s.request(
        "POST", "/mcp?token=secret123",
        json{{"jsonrpc", "2.0"},
             {"id", 1},
             {"method", "initialize"},
             {"params",
              {{"protocolVersion", "2025-06-18"},
               {"capabilities", json::object()},
               {"clientInfo", {{"name", "t"}, {"version", "0"}}}}}}
            .dump(),
        {{"Content-Type", "application/json"}});
    check(init2.status == 200 && !s.header(init2, "Mcp-Session-Id").empty(),
          "query token POST");
  }
}

static void test_cli_and_bind(const std::string &bin) {
  {
    Child c = spawn_child(bin, {"--nope"}, true);
    int code = 0;
    check(c.valid() && wait_child(c, 5000, code) && code == 2,
          "unknown flag exit 2");
  }
  {
    Child c = spawn_child(bin, {"--help"}, true);
    int code = 0;
    check(c.valid() && wait_child(c, 5000, code) && code == 0,
          "help exit 0");
  }
  {
    Child c = spawn_child(bin, {"--version"}, true);
    int code = 0;
    check(c.valid() && wait_child(c, 5000, code) && code == 0,
          "version exit 0");
  }
  {
    Child c = spawn_child(bin, {"--fs-root", "/no/such/dir/ggmcp"}, true);
    int code = 0;
    check(c.valid() && wait_child(c, 5000, code) && code == 2,
          "unusable root exit 2");
  }
  {
    Server s(bin);
    if (!s.start()) {
      check(false, "bind server starts");
      return;
    }
    std::error_code ec;
    fs::path root2 = fs::temp_directory_path() / ("ggmcp-e2e-2-" + unique_suffix());
    fs::create_directories(root2, ec);
    Child c = spawn_child(bin,
                          {"--host", "127.0.0.1", "--port", std::to_string(s.port),
                           "--fs-root", root2.string()},
                          true);
    int code = 0;
    check(c.valid() && wait_child(c, 5000, code) && code == 2,
          "second instance bind exit 2");
    fs::remove_all(root2, ec);
  }
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::cerr << "usage: ggmcp_e2e <ggmcp-binary>\n";
    return 2;
  }
  std::string bin = argv[1];
  test_default_server(bin);
  test_policies(bin);
  test_alias_and_endpoint(bin);
  test_origin_and_cors(bin);
  test_auth(bin);
  test_cli_and_bind(bin);
  if (g_failures) {
    std::cerr << g_failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "all e2e checks passed\n";
  return 0;
}
