#include "server.h"

#include "rpc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <iostream>
#include <random>
#include <sstream>
#include <thread>

#ifdef _WIN32
#endif

using json = nlohmann::json;

static const char *kVersion = "1.0.0";

static std::string trim_copy(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
  return s.substr(a, b - a);
}

static std::string lower_copy(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

static bool iequals(const std::string &a, const std::string &b) {
  return lower_copy(a) == lower_copy(b);
}

static std::string dump_json(const json &j) {
  return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

static void send_json(httplib::Response &res, const json &j, int status = 200) {
  res.status = status;
  res.set_content(dump_json(j), "application/json");
}

static void send_http_text(httplib::Response &res, int status,
                           const std::string &msg) {
  res.status = status;
  res.set_content(msg, "text/plain");
}

static void send_empty(httplib::Response &res, int status) {
  res.status = status;
  res.body.clear();
  res.set_header("Content-Length", "0");
}

static void send_rpc_result(httplib::Response &res, const json &id,
                            const json &result) {
  json out;
  out["jsonrpc"] = "2.0";
  out["id"] = id;
  out["result"] = result;
  send_json(res, out);
}

static void send_rpc_error(httplib::Response &res, const json &id, int code,
                           const std::string &message) {
  json err;
  err["code"] = code;
  err["message"] = message;
  json out;
  out["jsonrpc"] = "2.0";
  out["id"] = id;
  out["error"] = err;
  send_json(res, out);
}

static bool split_origin_host_port(const std::string &origin,
                                   std::string &host, std::string &port) {
  std::string s = origin;
  auto pos = s.find("://");
  std::string scheme = "http";
  if (pos != std::string::npos) {
    scheme = lower_copy(s.substr(0, pos));
    s = s.substr(pos + 3);
  }
  auto slash = s.find('/');
  if (slash != std::string::npos) s = s.substr(0, slash);
  if (s.empty()) return false;
  if (s[0] == '[') {
    auto close = s.find(']');
    if (close == std::string::npos) return false;
    host = s.substr(0, close + 1);
    if (close + 1 < s.size() && s[close + 1] == ':') {
      port = s.substr(close + 2);
    }
  } else {
    auto colon = s.rfind(':');
    if (colon != std::string::npos) {
      host = s.substr(0, colon);
      port = s.substr(colon + 1);
    } else {
      host = s;
    }
  }
  if (port.empty()) {
    port = scheme == "https" ? "443" : "80";
  }
  host = lower_copy(host);
  return !host.empty();
}

static bool host_header_matches_origin(const std::string &origin,
                                       const std::string &host_header) {
  if (host_header.empty()) return false;
  std::string oh, op;
  if (!split_origin_host_port(origin, oh, op)) return false;
  std::string hh, hp;
  std::string h = host_header;
  auto pos = h.find("://");
  if (pos != std::string::npos) h = h.substr(pos + 3);
  auto slash = h.find('/');
  if (slash != std::string::npos) h = h.substr(0, slash);
  if (h.empty()) return false;
  if (h[0] == '[') {
    auto close = h.find(']');
    if (close == std::string::npos) return false;
    hh = h.substr(0, close + 1);
    if (close + 1 < h.size() && h[close + 1] == ':') {
      hp = h.substr(close + 2);
    }
  } else {
    auto colon = h.rfind(':');
    if (colon != std::string::npos) {
      hh = h.substr(0, colon);
      hp = h.substr(colon + 1);
    } else {
      hh = h;
    }
  }
  if (hp.empty()) hp = "80";
  return lower_copy(hh) == oh && hp == op;
}

McpServer::McpServer(Config cfg, std::vector<Tool> tools)
    : cfg_(std::move(cfg)), tools_(std::move(tools)) {
  for (size_t i = 0; i < tools_.size(); ++i) {
    tool_index_[published_tool_name(cfg_, tools_[i].base_name)] = i;
  }
  setup_routes();
}

bool McpServer::bind() {
  svr_.set_socket_options([](socket_t sock) {
#ifdef _WIN32
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char *>(&yes), sizeof(yes));
#else
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
  });
  svr_.set_logger([](const httplib::Request &, const httplib::Response &) {});
  svr_.set_exception_handler([](const httplib::Request &,
                                httplib::Response &res, std::exception_ptr) {
    res.status = 500;
    res.set_content("internal error", "text/plain");
  });
  return svr_.bind_to_port(cfg_.host, cfg_.port);
}

void McpServer::listen() { svr_.listen_after_bind(); }

void McpServer::wait_until_ready() { svr_.wait_until_ready(); }

void McpServer::stop() { svr_.stop(); }

void McpServer::print_startup() const {
  auto names = published_tool_names(cfg_, tools_);
  std::cout << "ggmcp " << kVersion << "\n";
  std::cout << "listening on http://" << cfg_.host << ":" << cfg_.port << "\n";
  std::cout << "endpoint: " << cfg_.endpoint << "\n";
  std::cout << "file tools: " << (cfg_.file_tools ? "enabled" : "disabled") << "\n";
  std::cout << "bash: " << (cfg_.bash_tools ? "enabled" : "disabled") << "\n";
  std::cout << "backends: file tools ("
            << (cfg_.file_tools ? "enabled" : "disabled") << "), bash ("
            << (cfg_.bash_tools ? "enabled" : "disabled") << ")\n";
  std::cout << "session policy: " << cfg_.session_policy << "\n";
  std::cout << "root: " << cfg_.fs_root << "\n";
  std::cout << "authorization: " << cfg_.auth_source << "\n";
  std::cout << "alias: " << (cfg_.alias.empty() ? std::string("(none)") : cfg_.alias)
            << "\n";
  std::cout << "instructions: "
            << (cfg_.instructions.empty() ? std::string("(none)") : cfg_.instructions)
            << "\n";
  std::cout << "tools: ";
  for (size_t i = 0; i < names.size(); ++i) {
    if (i) std::cout << ", ";
    std::cout << names[i];
  }
  std::cout << "\n";
  std::cout.flush();
}

std::string McpServer::generate_session_id() const {
  static std::atomic<uint64_t> counter{0};
  std::random_device rd;
  uint64_t seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
                  static_cast<uint64_t>(
                      std::chrono::steady_clock::now().time_since_epoch().count()) ^
                  counter.fetch_add(1);
  std::mt19937_64 gen(seed);
  static const char hex[] = "0123456789abcdef";
  std::string id;
  id.reserve(40);
  for (int i = 0; i < 20; ++i) {
    unsigned char b = static_cast<unsigned char>(gen() & 0xff);
    id.push_back(hex[b >> 4]);
    id.push_back(hex[b & 15]);
  }
  return id;
}

bool McpServer::origin_allowed(const std::string &origin,
                               const std::string &host) const {
  if (origin.empty()) return true;
  bool wildcard = false;
  for (const auto &a : cfg_.allow_origins) {
    if (a == "*") {
      wildcard = true;
      break;
    }
  }
  if (wildcard) return true;
  std::string o = origin;
  while (!o.empty() && o.back() == '/') o.pop_back();
  for (const auto &a : cfg_.allow_origins) {
    std::string x = a;
    while (!x.empty() && x.back() == '/') x.pop_back();
    if (iequals(x, o)) return true;
  }
  if (cfg_.strict_origin && host_header_matches_origin(o, host)) return true;
  if (cfg_.allow_origins.empty() && !cfg_.strict_origin) return true;
  return false;
}

void McpServer::add_cors_headers(httplib::Response &res,
                                 const std::string &origin,
                                 const httplib::Request *req,
                                 bool preflight) const {
  bool wildcard = false;
  for (const auto &a : cfg_.allow_origins) {
    if (a == "*") {
      wildcard = true;
      break;
    }
  }
  if (cfg_.allow_origins.empty() && !cfg_.strict_origin) wildcard = true;
  if (wildcard) {
    res.set_header("Access-Control-Allow-Origin", "*");
  } else if (!origin.empty()) {
    res.set_header("Access-Control-Allow-Origin", origin);
  }
  res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id");
  if (preflight) {
    res.set_header("Access-Control-Allow-Methods", "POST, GET, DELETE, OPTIONS");
    std::string allow_headers =
        "Content-Type, Accept, Authorization, Mcp-Session-Id";
    if (req) {
      std::string requested = req->get_header_value("Access-Control-Request-Headers");
      if (!requested.empty()) allow_headers += ", " + requested;
    }
    res.set_header("Access-Control-Allow-Headers", allow_headers);
    res.set_header("Access-Control-Max-Age", "86400");
  }
  if (!wildcard && !origin.empty()) {
    res.set_header("Vary", "Origin");
  }
}

bool McpServer::authorized(const httplib::Request &req) const {
  if (!cfg_.require_token) return true;
  std::string auth = req.get_header_value("Authorization");
  if (!auth.empty()) {
    auto sp = auth.find(' ');
    std::string scheme = sp == std::string::npos ? auth : auth.substr(0, sp);
    if (iequals(scheme, "Bearer")) {
      std::string tok = sp == std::string::npos ? std::string() : trim_copy(auth.substr(sp + 1));
      if (!tok.empty() && tok == cfg_.token) return true;
    }
  }
  for (const char *key : {"token", "access_token"}) {
    if (req.has_param(key)) {
      std::string v = req.get_param_value(key);
      if (!v.empty() && v == cfg_.token) return true;
    }
  }
  return false;
}

void McpServer::setup_routes() {
  svr_.set_pre_routing_handler(
      [this](const httplib::Request &req, httplib::Response &res) {
        std::string origin = req.get_header_value("Origin");
        std::string host = req.get_header_value("Host");
        bool allowed = origin_allowed(origin, host);
        if (req.method == "OPTIONS") {
          if (!allowed) {
            send_http_text(res, 403, "origin not allowed");
            return httplib::Server::HandlerResponse::Handled;
          }
          if (!cfg_.no_cors) add_cors_headers(res, origin, &req, true);
          send_empty(res, 204);
          return httplib::Server::HandlerResponse::Handled;
        }
        if (allowed && !cfg_.no_cors) add_cors_headers(res, origin, &req, false);
        return httplib::Server::HandlerResponse::Unhandled;
      });

  svr_.set_post_routing_handler(
      [this](const httplib::Request &req, httplib::Response &res) {
        if (req.method == "OPTIONS") return;
        std::string origin = req.get_header_value("Origin");
        std::string host = req.get_header_value("Host");
        if (!origin_allowed(origin, host)) {
          send_http_text(res, 403, "origin not allowed");
          return;
        }
        if (!authorized(req)) {
          res.status = 401;
          res.set_header("WWW-Authenticate", "Bearer");
          res.set_content("unauthorized", "text/plain");
        }
      });

  svr_.Post(cfg_.endpoint,
            [this](const httplib::Request &req, httplib::Response &res) {
              handle_post(req, res);
            });
  svr_.Delete(cfg_.endpoint,
              [this](const httplib::Request &req, httplib::Response &res) {
                handle_delete(req, res);
              });
  svr_.Get(cfg_.endpoint,
           [this](const httplib::Request &req, httplib::Response &res) {
             handle_get_endpoint(req, res);
           });
  svr_.Get("/health",
           [this](const httplib::Request &req, httplib::Response &res) {
             handle_health(req, res);
           });
  svr_.Get("/",
           [this](const httplib::Request &req, httplib::Response &res) {
             handle_index(req, res);
           });
}

bool McpServer::guard(const httplib::Request &req,
                      httplib::Response &res) const {
  std::string origin = req.get_header_value("Origin");
  std::string host = req.get_header_value("Host");
  if (!origin_allowed(origin, host)) {
    send_http_text(res, 403, "origin not allowed");
    return false;
  }
  if (!authorized(req)) {
    res.status = 401;
    res.set_header("WWW-Authenticate", "Bearer");
    res.set_content("unauthorized", "text/plain");
    return false;
  }
  return true;
}

void McpServer::handle_post(const httplib::Request &req, httplib::Response &res) {
  if (!guard(req, res)) return;
  json body;
  try {
    body = json::parse(req.body);
  } catch (...) {
    send_http_text(res, 400, "invalid JSON");
    return;
  }

  if (body.is_array()) {
    send_rpc_error(res, nullptr, -32600, "Invalid Request");
    return;
  }
  if (!body.is_object()) {
    send_rpc_error(res, nullptr, -32600, "Invalid Request");
    return;
  }

  bool has_id = body.contains("id");
  json id = has_id ? body["id"] : json(nullptr);
  if (has_id && !(id.is_null() || id.is_string() ||
                  id.is_number_integer() || id.is_number_unsigned() ||
                  id.is_number_float())) {
    send_rpc_error(res, nullptr, -32600, "Invalid Request");
    return;
  }

  auto jr = body.find("jsonrpc");
  if (jr == body.end() || !jr->is_string() || jr->get<std::string>() != "2.0") {
    send_rpc_error(res, has_id ? id : json(nullptr), -32600, "Invalid Request");
    return;
  }
  auto mit = body.find("method");
  if (mit == body.end() || !mit->is_string()) {
    send_rpc_error(res, has_id ? id : json(nullptr), -32600, "Invalid Request");
    return;
  }
  std::string method = mit->get<std::string>();

  json params = json::object();
  auto pit = body.find("params");
  if (pit != body.end() && !pit->is_null()) {
    params = *pit;
  }

  std::string sid = trim_copy(req.get_header_value("Mcp-Session-Id"));
  bool stateless = cfg_.session_policy == "stateless";
  bool strict = cfg_.session_policy == "strict";
  bool method_init = method == "initialize";
  bool method_ping = method == "ping";
  bool method_initialized = method == "notifications/initialized";

  if (!has_id) {
    if (!stateless && !sid.empty()) {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      auto it = sessions_.find(sid);
      if (it == sessions_.end()) {
        send_http_text(res, 404, "unknown session");
        return;
      } else if (method_initialized) {
        it->second.initialized = true;
      }
    } else if (!stateless && method_initialized && strict && sid.empty()) {
      send_http_text(res, 400, "session required");
      return;
    }
    send_empty(res, 202);
    return;
  }

  std::string session_id;
  bool session_initialized = false;
  if (!stateless) {
    if (!sid.empty()) {
      {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        auto it = sessions_.find(sid);
        if (it == sessions_.end()) {
          send_http_text(res, 404, "unknown session");
          return;
        }
        session_id = sid;
        session_initialized = it->second.initialized;
      }
      if (method_init) {
        send_rpc_error(res, id, -32600, "session is already initialized");
        return;
      }
      if (strict && !method_ping && !method_initialized && !session_initialized) {
        send_http_text(res, 400, "session is not initialized");
        return;
      }
    } else {
      if (strict && !method_init && !method_ping) {
        send_http_text(res, 400, "session required");
        return;
      }
    }
  }

  if (method_initialized) {
    if (!stateless && !sid.empty()) {
      std::lock_guard<std::mutex> lock(sessions_mutex_);
      auto it = sessions_.find(sid);
      if (it != sessions_.end()) it->second.initialized = true;
    }
    send_rpc_result(res, id, json::object());
    return;
  }

  try {
    if (method_init) {
      if (!params.is_object()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      std::string requested_version = "2025-06-18";
      if (params.contains("protocolVersion")) {
        const json &pv = params["protocolVersion"];
        if (!pv.is_string()) {
          send_rpc_error(res, id, -32602, "Invalid params");
          return;
        }
        requested_version = pv.get<std::string>();
      }
      const std::string supported[] = {"2024-11-05", "2025-03-26", "2025-06-18"};
      std::string negotiated = "2025-06-18";
      for (const auto &v : supported) {
        if (v == requested_version) {
          negotiated = requested_version;
          break;
        }
      }
      json result;
      result["protocolVersion"] = negotiated;
      result["capabilities"] = {{"tools", json::object()}};
      result["serverInfo"] = {{"name", "ggmcp"},
                              {"title", "ggmcp"},
                              {"version", kVersion}};
      if (!cfg_.instructions.empty()) {
        result["instructions"] = cfg_.instructions;
      }
      if (!stateless) {
        std::string new_id;
        {
          std::lock_guard<std::mutex> lock(sessions_mutex_);
          do {
            new_id = generate_session_id();
          } while (sessions_.count(new_id) != 0);
          SessionState st;
          st.id = new_id;
          st.initialized = false;
          sessions_.emplace(new_id, st);
        }
        res.set_header("Mcp-Session-Id", new_id);
      }
      send_rpc_result(res, id, result);
      return;
    }

    if (method == "ping") {
      if (!params.is_object() && !params.is_array()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      send_rpc_result(res, id, json::object());
      return;
    }

    if (method == "tools/list") {
      if (!params.is_object()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      json list = json::array();
      for (const auto &t : tools_) {
        json item;
        item["name"] = published_tool_name(cfg_, t.base_name);
        item["description"] = t.description;
        item["inputSchema"] = t.input_schema;
        list.push_back(std::move(item));
      }
      json result;
      result["tools"] = std::move(list);
      send_rpc_result(res, id, result);
      return;
    }

    if (method == "resources/list") {
      if (!params.is_object()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      json result;
      result["resources"] = json::array();
      send_rpc_result(res, id, result);
      return;
    }

    if (method == "prompts/list") {
      if (!params.is_object()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      json result;
      result["prompts"] = json::array();
      send_rpc_result(res, id, result);
      return;
    }

    if (method == "tools/call") {
      if (!params.is_object()) {
        send_rpc_error(res, id, -32602, "Invalid params");
        return;
      }
      auto nit = params.find("name");
      if (nit == params.end() || !nit->is_string()) {
        send_rpc_error(res, id, -32602, "Invalid params: name is required");
        return;
      }
      std::string name = nit->get<std::string>();
      json args = json::object();
      auto ait = params.find("arguments");
      if (ait != params.end() && !ait->is_null()) {
        if (!ait->is_object()) {
          send_rpc_error(res, id, -32602, "Invalid params: arguments must be an object");
          return;
        }
        args = *ait;
      }
      auto ti = tool_index_.find(name);
      if (ti == tool_index_.end()) {
        std::string msg = "Unknown tool: \"" + name + "\"";
        if (cfg_.alias.empty()) {
          msg += " (this server publishes bare tool names, without a prefix)";
        } else {
          msg += " (this server publishes tools with prefix \"" + cfg_.alias + "-\")";
        }
        send_rpc_error(res, id, -32602, msg);
        return;
      }
      CallContext ctx;
      ctx.root = cfg_.fs_root;
      ctx.allow_outside_root = cfg_.allow_outside_root;
      ctx.session_id = session_id;
      ctx.transport = "streamable-http";
      std::string peer = req.remote_addr;
      if (req.remote_port >= 0) {
        peer += ":" + std::to_string(req.remote_port);
      }
      ctx.peer = peer;
      const Tool &tool = tools_[ti->second];
      ToolResult tr;
      try {
        tr = tool.handler(args, ctx);
      } catch (const RpcError &e) {
        send_rpc_error(res, id, e.code, e.message);
        return;
      } catch (const std::exception &e) {
        send_rpc_error(res, id, -32603, std::string("Internal error: ") + e.what());
        return;
      }
      json content = json::array();
      json block;
      block["type"] = "text";
      block["text"] = tr.text;
      content.push_back(std::move(block));
      json result;
      result["content"] = std::move(content);
      result["isError"] = tr.is_error;
      send_rpc_result(res, id, result);
      return;
    }

    send_rpc_error(res, id, -32601, "Method not found: " + method);
  } catch (const RpcError &e) {
    send_rpc_error(res, id, e.code, e.message);
  } catch (const std::exception &e) {
    send_rpc_error(res, id, -32603, std::string("Internal error: ") + e.what());
  }
}

void McpServer::handle_delete(const httplib::Request &req,
                              httplib::Response &res) {
  if (!guard(req, res)) return;
  if (cfg_.session_policy == "stateless") {
    res.set_header("Allow", "POST");
    send_empty(res, 405);
    return;
  }
  std::string sid = trim_copy(req.get_header_value("Mcp-Session-Id"));
  if (sid.empty()) {
    send_http_text(res, 400, "session required");
    return;
  }
  std::lock_guard<std::mutex> lock(sessions_mutex_);
  auto it = sessions_.find(sid);
  if (it == sessions_.end()) {
    send_http_text(res, 404, "unknown session");
    return;
  }
  sessions_.erase(it);
  send_empty(res, 204);
}

void McpServer::handle_get_endpoint(const httplib::Request &req,
                                    httplib::Response &res) {
  if (!guard(req, res)) return;
  res.set_header("Allow", "POST, DELETE");
  send_empty(res, 405);
}

void McpServer::handle_health(const httplib::Request &req,
                              httplib::Response &res) {
  if (!guard(req, res)) return;
  size_t count = 0;
  {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    count = sessions_.size();
  }
  json j;
  j["root"] = cfg_.fs_root;
  j["policy"] = cfg_.session_policy;
  j["alias"] = cfg_.alias;
  j["tools"] = published_tool_names(cfg_, tools_);
  j["sessions"] = count;
  send_json(res, j);
}

void McpServer::handle_index(const httplib::Request &req,
                             httplib::Response &res) {
  if (!guard(req, res)) return;
  auto names = published_tool_names(cfg_, tools_);
  std::string tools_str;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i) tools_str += ", ";
    tools_str += names[i];
  }
  std::string html;
  html += "<!doctype html>\n<html><head><meta charset=\"utf-8\"><title>ggmcp</title></head><body>\n";
  html += "<h1>ggmcp</h1>\n";
  html += "<p>Model Context Protocol server over Streamable HTTP, tools only.</p>\n";
  html += "<p>Endpoint: <code>" + cfg_.endpoint + "</code></p>\n";
  html += "<p>Health: <a href=\"/health\">/health</a></p>\n";
  html += "<p>Session policy: " + cfg_.session_policy + "</p>\n";
  html += "<p>Tools: " + tools_str + "</p>\n";
  html += "<pre>curl -s http://" + cfg_.host + ":" + std::to_string(cfg_.port) +
          cfg_.endpoint + " -H Content-Type:application/json -H Accept:application/json -d "
          "'{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"curl\",\"version\":\"0\"}}}'</pre>\n";
  html += "</body></html>\n";
  res.status = 200;
  res.set_content(html, "text/html");
}
