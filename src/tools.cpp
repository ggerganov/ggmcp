#include "tools.h"

#include "fsutil.h"
#include "shell.h"
#include "rpc.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>

using json = nlohmann::json;
namespace fs = std::filesystem;

static const json &require_arg(const json &args, const char *key) {
  if (!args.is_object()) {
    throw RpcError(-32602, "arguments must be an object");
  }
  auto it = args.find(key);
  if (it == args.end()) {
    throw RpcError(-32602, std::string("missing required argument: ") + key);
  }
  return *it;
}

static std::string require_string(const json &args, const char *key) {
  const json &v = require_arg(args, key);
  if (!v.is_string()) {
    throw RpcError(-32602, std::string("argument ") + key + " must be a string");
  }
  return v.get<std::string>();
}

static std::string optional_string(const json &args, const char *key,
                                   const std::string &def) {
  auto it = args.find(key);
  if (it == args.end()) return def;
  if (!it->is_string()) {
    throw RpcError(-32602, std::string("argument ") + key + " must be a string");
  }
  return it->get<std::string>();
}

static bool optional_bool(const json &args, const char *key, bool def) {
  auto it = args.find(key);
  if (it == args.end()) return def;
  if (!it->is_boolean()) {
    throw RpcError(-32602, std::string("argument ") + key + " must be a boolean");
  }
  return it->get<bool>();
}

static long long require_integer_value(const json &v, const char *key) {
  if (v.is_number_integer() || v.is_number_unsigned()) {
    return v.get<long long>();
  }
  if (v.is_number_float()) {
    double d = v.get<double>();
    if (std::isfinite(d) && std::floor(d) == d &&
        d >= -9007199254740992.0 && d <= 9007199254740992.0) {
      return static_cast<long long>(d);
    }
  }
  throw RpcError(-32602, std::string("argument ") + key + " must be an integer");
}

static long long optional_integer(const json &args, const char *key,
                                  long long def, bool &present) {
  auto it = args.find(key);
  if (it == args.end()) {
    present = false;
    return def;
  }
  present = true;
  return require_integer_value(*it, key);
}

static std::string upper_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return s;
}

static std::string now_iso8601_utc(long long &epoch_ms) {
  auto now = std::chrono::system_clock::now();
  epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                 now.time_since_epoch())
                 .count();
  time_t secs = std::chrono::duration_cast<std::chrono::seconds>(
                    now.time_since_epoch())
                    .count();
  struct tm tmv{};
#ifdef _WIN32
  gmtime_s(&tmv, &secs);
#else
  gmtime_r(&secs, &tmv);
#endif
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
  long long millis = ((epoch_ms % 1000) + 1000) % 1000;
  char msbuf[16];
  std::snprintf(msbuf, sizeof(msbuf), ".%03lldZ", millis);
  return std::string(buf) + msbuf;
}

static ToolResult text_result(std::string text, bool is_error = false) {
  return ToolResult{std::move(text), is_error};
}

static ToolResult tool_hello(const json &args, const CallContext &) {
  if (!args.is_object()) {
    throw RpcError(-32602, "arguments must be an object");
  }
  std::string name = optional_string(args, "name", "world");
  bool loud = optional_bool(args, "loud", false);
  std::string s = "Hello, " + name + "!";
  if (loud) s = upper_ascii(s);
  return text_result(s);
}

static ToolResult tool_echo(const json &args, const CallContext &) {
  std::string msg = require_string(args, "message");
  return text_result(msg);
}

static ToolResult tool_utc_now(const json &args, const CallContext &) {
  if (!args.is_object()) {
    throw RpcError(-32602, "arguments must be an object");
  }
  long long epoch_ms = 0;
  std::string iso = now_iso8601_utc(epoch_ms);
  return text_result(iso + " (epoch_ms=" + std::to_string(epoch_ms) + " millis)");
}

static ToolResult tool_whoami(const json &args, const CallContext &ctx) {
  if (!args.is_object()) {
    throw RpcError(-32602, "arguments must be an object");
  }
  std::string text;
  text += "root: " + ctx.root + "\n";
  text += std::string("confinement: ") +
          (ctx.allow_outside_root ? "disabled (unconfined)" : "enabled (confined)") +
          "\n";
  text += "peer: " + (ctx.peer.empty() ? std::string("unknown") : ctx.peer) + "\n";
  text += "transport: " + ctx.transport + "\n";
  text += "session: " + (ctx.session_id.empty() ? std::string("none") : ctx.session_id);
  return text_result(text);
}

static ToolResult tool_read(const json &args, const CallContext &ctx) {
  std::string requested = require_string(args, "path");
  bool has_offset = false, has_limit = false;
  long long offset = optional_integer(args, "offset", 1, has_offset);
  long long limit = optional_integer(args, "limit", -1, has_limit);
  if (offset < 1) {
    return text_result("offset must be at least 1", true);
  }
  if (has_limit && limit < 0) {
    return text_result("limit must not be negative", true);
  }

  fs::path resolved;
  std::string err;
  if (!resolve_confined_path(ctx.root, ctx.allow_outside_root, requested, resolved,
                             err)) {
    return text_result(err, true);
  }
  std::string data;
  if (!read_file_bytes(resolved, data, err)) {
    return text_result("cannot read \"" + requested + "\": " + err, true);
  }
  if (!has_offset && !has_limit) {
    return text_result(std::move(data));
  }

  std::string out;
  long long line = 1;
  size_t pos = 0;
  long long taken = 0;
  while (pos < data.size()) {
    size_t nl = data.find('\n', pos);
    size_t end = nl == std::string::npos ? data.size() : nl + 1;
    if (line >= offset) {
      if (!has_limit || taken < limit) {
        out.append(data, pos, end - pos);
        taken++;
      } else {
        break;
      }
    }
    pos = end;
    line++;
  }
  return text_result(std::move(out));
}

static ToolResult tool_write(const json &args, const CallContext &ctx) {
  std::string requested = require_string(args, "path");
  std::string content = require_string(args, "content");
  bool append = optional_bool(args, "append", false);

  fs::path resolved;
  std::string err;
  if (!resolve_confined_path(ctx.root, ctx.allow_outside_root, requested, resolved,
                             err)) {
    return text_result(err, true);
  }

  std::vector<fs::path> created;
  fs::path parent = resolved.parent_path();
  if (!parent.empty() && !ensure_parent_dirs(parent, created, err)) {
    remove_created_dirs(created);
    return text_result("cannot write \"" + requested + "\": " + err, true);
  }

  bool ok = append ? write_file_append(resolved, content, err)
                   : write_file_atomic(resolved, content, err);
  if (!ok) {
    remove_created_dirs(created);
    return text_result("cannot write \"" + requested + "\": " + err, true);
  }
  created.clear();
  std::string verb = append ? "appended " : "wrote ";
  return text_result(verb + std::to_string(content.size()) + " bytes to \"" +
                     requested + "\"");
}

static ToolResult tool_edit(const json &args, const CallContext &ctx) {
  std::string requested = require_string(args, "path");
  const json &edits = require_arg(args, "edits");
  if (!edits.is_array()) {
    throw RpcError(-32602, "argument edits must be an array");
  }

  fs::path resolved;
  std::string err;
  if (!resolve_confined_path(ctx.root, ctx.allow_outside_root, requested, resolved,
                             err)) {
    return text_result(err, true);
  }
  std::string content;
  if (!read_file_bytes(resolved, content, err)) {
    return text_result("cannot read \"" + requested + "\": " + err, true);
  }

  size_t applied = 0;
  for (size_t i = 0; i < edits.size(); ++i) {
    const json &e = edits[i];
    if (!e.is_object()) {
      throw RpcError(-32602, "each edit must be an object");
    }
    std::string old_text = require_string(e, "oldText");
    std::string new_text = require_string(e, "newText");
    bool replace_all = optional_bool(e, "replace", false);
    if (old_text.empty()) {
      return text_result("edit " + std::to_string(i + 1) +
                             " failed: oldText must not be empty",
                         true);
    }
    size_t pos = content.find(old_text);
    if (pos == std::string::npos) {
      return text_result("edit " + std::to_string(i + 1) +
                             " failed: oldText not found in \"" + requested + "\"",
                         true);
    }
    if (!replace_all) {
      content.replace(pos, old_text.size(), new_text);
    } else {
      std::string out;
      out.reserve(content.size());
      size_t last = 0;
      size_t p = 0;
      while ((p = content.find(old_text, p)) != std::string::npos) {
        out.append(content, last, p - last);
        out.append(new_text);
        p += old_text.size();
        last = p;
      }
      out.append(content, last, content.size() - last);
      content.swap(out);
    }
    applied++;
  }

  if (!write_file_atomic(resolved, content, err)) {
    return text_result("cannot write \"" + requested + "\": " + err, true);
  }
  return text_result("applied " + std::to_string(applied) + " edit" +
                     (applied == 1 ? "" : "s") + " to \"" + requested + "\"");
}

static ToolResult tool_bash(const json &args, const CallContext &) {
  std::string command = require_string(args, "command");
  double timeout_s = 60.0;
  auto it = args.find("timeout");
  if (it != args.end()) {
    if (!it->is_number()) {
      throw RpcError(-32602, "argument timeout must be a number");
    }
    timeout_s = it->get<double>();
    if (!(timeout_s > 0.0) || !std::isfinite(timeout_s)) {
      return text_result("timeout must be a positive number", true);
    }
    if (timeout_s > 86400.0) timeout_s = 86400.0;
  }
  long long timeout_ms = static_cast<long long>(std::llround(timeout_s * 1000.0));
  CommandResult r = run_command(command, timeout_ms);
  if (r.spawn_error) {
    return text_result("failed to run command: " + r.spawn_message, true);
  }
  std::string text;
  if (r.timed_out) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3g", timeout_s);
    text += "timed out after ";
    text += buf;
    text += " seconds\n";
  }
  text += "exit code: " + std::to_string(r.exit_code) + "\n";
  text += "stdout:\n";
  text += r.out;
  if (!r.out.empty() && r.out.back() != '\n') text += "\n";
  text += "stderr:\n";
  text += r.err;
  if (!r.err.empty() && r.err.back() != '\n') text += "\n";
  bool is_error = r.timed_out || r.exit_code != 0;
  return text_result(std::move(text), is_error);
}

static json schema_object(json properties, json required = json::array()) {
  if (properties.is_null()) properties = json::object();
  json s = json::object();
  s["type"] = "object";
  s["properties"] = std::move(properties);
  if (!required.empty()) s["required"] = std::move(required);
  return s;
}

std::vector<Tool> build_tools(const Config &cfg) {
  std::vector<Tool> tools;

  tools.push_back(Tool{
      "hello", "Greet someone.",
      schema_object({{"name", {{"type", "string"}, {"default", "world"}}},
                     {"loud", {{"type", "boolean"}, {"default", false}}}}),
      tool_hello});

  tools.push_back(Tool{
      "echo", "Return a message unchanged.",
      schema_object({{"message", {{"type", "string"}}}}, {"message"}),
      tool_echo});

  tools.push_back(Tool{
      "utc_now", "The current UTC time, as ISO-8601 and epoch milliseconds.",
      schema_object({}), tool_utc_now});

  tools.push_back(Tool{
      "whoami",
      "Describe the live session: the root, its confinement, the peer address, "
      "the transport and the session id.",
      schema_object({}), tool_whoami});

  if (cfg.file_tools) {
    tools.push_back(Tool{
        "read", "Read a file under the root by line.",
        schema_object(
            {{"path", {{"type", "string"}}},
             {"offset",
              {{"type", "integer"},
               {"default", 1},
               {"description", "First line to read, 1 based."}}},
             {"limit",
              {{"type", "integer"},
               {"description", "How many lines to read. Default: the rest."}}}},
            {"path"}),
        tool_read});

    tools.push_back(Tool{
        "write",
        "Create or replace a file. A replace is atomic; append adds to the end.",
        schema_object(
            {{"path", {{"type", "string"}}},
             {"content", {{"type", "string"}}},
             {"append", {{"type", "boolean"}, {"default", false}}}},
            {"path", "content"}),
        tool_write});

    tools.push_back(Tool{
        "edit",
        "Replace exact text in a file. Every edit applies, or none of them does. "
        "'replace' applies an edit to every occurrence rather than the first.",
        schema_object(
            {{"path", {{"type", "string"}}},
             {"edits",
              {{"type", "array"},
               {"items",
                {{"type", "object"},
                 {"properties",
                  {{"oldText", {{"type", "string"}}},
                   {"newText", {{"type", "string"}}},
                   {"replace", {{"type", "boolean"}, {"default", false}}}}},
                 {"required", {"oldText", "newText"}}}}}}},
            {"path", "edits"}),
        tool_edit});
  }

  if (cfg.bash_tools) {
    tools.push_back(Tool{
        "bash",
        "Run a command with /bin/sh -c and report stdout, stderr and the exit "
        "code. A non-zero exit is reported with isError set. Not confined by "
        "the root.",
        schema_object(
            {{"command", {{"type", "string"}}},
             {"timeout",
              {{"type", "number"},
               {"default", 60},
               {"description", "Seconds to wait. Default: 60."}}}},
            {"command"}),
        tool_bash});
  }

  return tools;
}

std::string published_tool_name(const Config &cfg, const std::string &base) {
  if (cfg.alias.empty()) return base;
  return cfg.alias + "-" + base;
}

std::vector<std::string> published_tool_names(const Config &cfg,
                                              const std::vector<Tool> &tools) {
  std::vector<std::string> names;
  names.reserve(tools.size());
  for (const auto &t : tools) {
    names.push_back(published_tool_name(cfg, t.base_name));
  }
  return names;
}
