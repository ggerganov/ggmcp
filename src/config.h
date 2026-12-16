#pragma once

#include <string>
#include <vector>

struct Config {
  std::string host = "0.0.0.0";
  int port = 9932;
  std::string endpoint = "/mcp";
  std::string fs_root;
  bool allow_outside_root = false;
  bool file_tools = true;
  bool bash_tools = true;
  std::string alias = "mcp";
  std::string instructions;
  std::string session_policy = "lenient";
  bool require_token = false;
  std::string token;
  std::string auth_source = "none";
  bool strict_origin = false;
  std::vector<std::string> allow_origins;
  bool no_cors = false;
  bool quiet = false;
};

struct ParseResult {
  bool ok = false;
  bool exited = false;
  int exit_code = 0;
  Config config;
};

ParseResult parse_args(int argc, char **argv);
std::string home_directory();
