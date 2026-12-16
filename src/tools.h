#pragma once

#include "config.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <vector>

struct CallContext {
  std::string root;
  bool allow_outside_root = false;
  std::string session_id;
  std::string peer;
  std::string transport;
};

struct ToolResult {
  std::string text;
  bool is_error = false;
};

struct Tool {
  std::string base_name;
  std::string description;
  nlohmann::json input_schema;
  std::function<ToolResult(const nlohmann::json &, const CallContext &)> handler;
};

std::vector<Tool> build_tools(const Config &cfg);
std::string published_tool_name(const Config &cfg, const std::string &base);
std::vector<std::string> published_tool_names(const Config &cfg,
                                              const std::vector<Tool> &tools);
