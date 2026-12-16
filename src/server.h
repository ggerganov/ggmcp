#pragma once

#include "config.h"
#include "tools.h"

#include <httplib.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct SessionState {
  std::string id;
  bool initialized = false;
};

class McpServer {
 public:
  McpServer(Config cfg, std::vector<Tool> tools);

  bool bind();
  void listen();
  void wait_until_ready();
  void stop();
  void print_startup() const;

 private:
  void setup_routes();
  bool origin_allowed(const std::string &origin, const std::string &host) const;
  void add_cors_headers(httplib::Response &res, const std::string &origin,
                        const httplib::Request *req, bool preflight) const;
  bool authorized(const httplib::Request &req) const;
  bool guard(const httplib::Request &req, httplib::Response &res) const;
  std::string generate_session_id() const;

  void handle_post(const httplib::Request &req, httplib::Response &res);
  void handle_delete(const httplib::Request &req, httplib::Response &res);
  void handle_get_endpoint(const httplib::Request &req, httplib::Response &res);
  void handle_health(const httplib::Request &req, httplib::Response &res);
  void handle_index(const httplib::Request &req, httplib::Response &res);

  Config cfg_;
  std::vector<Tool> tools_;
  std::unordered_map<std::string, size_t> tool_index_;
  mutable std::mutex sessions_mutex_;
  std::unordered_map<std::string, SessionState> sessions_;
  httplib::Server svr_;
};
