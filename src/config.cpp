#include "config.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;

static const char *kVersion = "1.0.0";

std::string home_directory() {
#ifdef _WIN32
  const char *v = std::getenv("USERPROFILE");
  if (v && *v) return std::string(v);
  const char *h = std::getenv("HOMEDRIVE");
  const char *p = std::getenv("HOMEPATH");
  if (h && p && *h && *p) return std::string(h) + std::string(p);
  return std::string();
#else
  const char *v = std::getenv("HOME");
  if (v && *v) return std::string(v);
  return std::string();
#endif
}

static std::string trim(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
  return s.substr(a, b - a);
}

static void print_help() {
  std::cout
      << "usage: ggmcp [options]\n"
      << "\n"
      << "Model Context Protocol server over Streamable HTTP (tools only).\n"
      << "\n"
      << "  --host HOST                listen host (default 0.0.0.0)\n"
      << "  --port PORT                listen port (default 9932)\n"
      << "  --endpoint PATH            MCP endpoint path (default /mcp)\n"
      << "  --fs-root PATH             root for file tools (default $HOME)\n"
      << "  --allow-outside-root       file tools are not confined (default off)\n"
      << "  --no-file-tools            disable read, write and edit (default on)\n"
      << "  --no-bash                  disable bash (default on)\n"
      << "  --alias ALIAS              tool name prefix (default mcp; empty publishes bare names)\n"
      << "  --instructions TEXT        instructions for MCP clients (default none)\n"
      << "  --session-policy POLICY    lenient, strict or stateless (default lenient)\n"
      << "  --require-token            require a bearer token (default off)\n"
      << "  --token-env NAME           token environment variable (default GGMCP_TOKEN)\n"
      << "  --token-file PATH          read the token from a file (default none)\n"
      << "  --token-stdin              read the token from stdin (default off)\n"
      << "  --strict-origin            only the Host origin and --allow-origin list (default off)\n"
      << "  --allow-origin ORIGIN      allow an origin, * for any (repeatable; default any)\n"
      << "  --no-cors                  do not send CORS headers (default CORS on)\n"
      << "  --quiet                    do not print startup details (default off)\n"
      << "  --help                     print this help and exit\n"
      << "  --version                  print version and exit\n";
}

static bool read_token_file(const std::string &path, std::string &out, std::string &err) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    err = "cannot read token file \"" + path + "\"";
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) {
    err = "cannot read token file \"" + path + "\"";
    return false;
  }
  out = trim(ss.str());
  if (out.empty()) {
    err = "token file \"" + path + "\" is empty";
    return false;
  }
  return true;
}

static bool read_token_stdin(std::string &out, std::string &err) {
  std::string line;
  if (!std::getline(std::cin, line)) {
    err = "cannot read token from stdin";
    return false;
  }
  out = trim(line);
  if (out.empty()) {
    err = "token from stdin is empty";
    return false;
  }
  return true;
}

ParseResult parse_args(int argc, char **argv) {
  ParseResult res;
  Config &cfg = res.config;

  bool token_env_given = false;
  bool token_file_given = false;
  bool token_stdin_given = false;
  std::string token_env_name = "GGMCP_TOKEN";
  std::string token_file_path;
  std::string fs_root_arg;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      print_help();
      res.ok = false;
      res.exited = true;
      res.exit_code = 0;
      return res;
    }
    if (arg == "--version") {
      std::cout << "ggmcp " << kVersion << "\n";
      res.ok = false;
      res.exited = true;
      res.exit_code = 0;
      return res;
    }
  }

  auto fail = [&](const std::string &msg) {
    std::cerr << "ggmcp: " << msg << "\n";
    res.ok = false;
    res.exited = true;
    res.exit_code = 2;
  };

  auto need_value = [&](int &i, const std::string &name, std::string &out,
                        bool &has_value) -> bool {
    has_value = false;
    if (i + 1 >= argc) {
      fail("missing value for " + name);
      return false;
    }
    out = argv[++i];
    has_value = true;
    return true;
  };

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    std::string name = arg;
    std::string value;
    bool has_inline = false;
    auto eq = arg.find('=');
    if (eq != std::string::npos && arg.rfind("--", 0) == 0) {
      name = arg.substr(0, eq);
      value = arg.substr(eq + 1);
      has_inline = true;
    }

    auto get_value = [&](std::string &out) -> bool {
      if (has_inline) {
        out = value;
        return true;
      }
      return need_value(i, name, out, has_inline);
    };

    if (name == "--help" || name == "-h") {
      print_help();
      res.ok = false;
      res.exited = true;
      res.exit_code = 0;
      return res;
    } else if (name == "--version") {
      std::cout << "ggmcp " << kVersion << "\n";
      res.ok = false;
      res.exited = true;
      res.exit_code = 0;
      return res;
    } else if (name == "--host") {
      if (!get_value(cfg.host)) return res;
      if (cfg.host.empty()) {
        fail("empty host");
        return res;
      }
    } else if (name == "--port") {
      std::string v;
      if (!get_value(v)) return res;
      if (v.empty()) {
        fail("invalid port: empty");
        return res;
      }
      bool digits = true;
      for (char c : v) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
          digits = false;
          break;
        }
      }
      if (!digits) {
        fail("invalid port: " + v);
        return res;
      }
      long long p = 0;
      try {
        p = std::stoll(v);
      } catch (...) {
        fail("invalid port: " + v);
        return res;
      }
      if (p < 1 || p > 65535) {
        fail("invalid port: " + v);
        return res;
      }
      cfg.port = static_cast<int>(p);
    } else if (name == "--endpoint") {
      if (!get_value(cfg.endpoint)) return res;
      if (cfg.endpoint.empty() || cfg.endpoint[0] != '/') {
        fail("endpoint must start with '/': \"" + cfg.endpoint + "\"");
        return res;
      }
    } else if (name == "--fs-root") {
      if (!get_value(fs_root_arg)) return res;
      if (fs_root_arg.empty()) {
        fail("empty --fs-root");
        return res;
      }
    } else if (name == "--allow-outside-root") {
      cfg.allow_outside_root = true;
    } else if (name == "--no-file-tools") {
      cfg.file_tools = false;
    } else if (name == "--no-bash") {
      cfg.bash_tools = false;
    } else if (name == "--alias") {
      if (!get_value(cfg.alias)) return res;
    } else if (name == "--instructions") {
      if (!get_value(cfg.instructions)) return res;
    } else if (name == "--session-policy" || name == "--sessions" ||
               name == "--session" || name == "--policy") {
      std::string v;
      if (!get_value(v)) return res;
      if (v != "lenient" && v != "strict" && v != "stateless") {
        fail("invalid session policy: " + v + " (expected lenient, strict or stateless)");
        return res;
      }
      cfg.session_policy = v;
    } else if (name == "--require-token") {
      cfg.require_token = true;
    } else if (name == "--token-env") {
      if (!get_value(token_env_name)) return res;
      if (token_env_name.empty()) {
        fail("empty --token-env");
        return res;
      }
      token_env_given = true;
    } else if (name == "--token-file") {
      if (!get_value(token_file_path)) return res;
      if (token_file_path.empty()) {
        fail("empty --token-file");
        return res;
      }
      token_file_given = true;
    } else if (name == "--token-stdin") {
      token_stdin_given = true;
    } else if (name == "--strict-origin") {
      cfg.strict_origin = true;
    } else if (name == "--allow-origin") {
      std::string v;
      if (!get_value(v)) return res;
      if (v.empty()) {
        fail("empty --allow-origin");
        return res;
      }
      size_t pos = 0;
      while (pos <= v.size()) {
        size_t comma = v.find(',', pos);
        std::string item = comma == std::string::npos ? v.substr(pos) : v.substr(pos, comma - pos);
        item = trim(item);
        if (!item.empty()) {
          while (!item.empty() && item.back() == '/') item.pop_back();
          cfg.allow_origins.push_back(item);
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
      }
    } else if (name == "--no-cors") {
      cfg.no_cors = true;
    } else if (name == "--quiet") {
      cfg.quiet = true;
    } else if (name.empty() || arg[0] != '-') {
      fail("unexpected argument: " + arg);
      return res;
    } else {
      fail("unknown option: " + name);
      return res;
    }
  }

  int token_sources = (token_env_given ? 1 : 0) + (token_file_given ? 1 : 0) +
                      (token_stdin_given ? 1 : 0);
  if (token_sources > 1) {
    fail("only one token source may be given");
    return res;
  }

  bool token_source_used = cfg.require_token || token_sources > 0;
  std::string token_err;
  if (token_source_used) {
    if (token_file_given) {
      if (!read_token_file(token_file_path, cfg.token, token_err)) {
        fail(token_err);
        return res;
      }
      cfg.auth_source = "file " + token_file_path;
    } else if (token_stdin_given) {
      if (!read_token_stdin(cfg.token, token_err)) {
        fail(token_err);
        return res;
      }
      cfg.auth_source = "stdin";
    } else {
      const char *v = std::getenv(token_env_name.c_str());
      if (!v) {
        fail("token environment variable " + token_env_name + " is not set");
        return res;
      }
      cfg.token = trim(std::string(v));
      if (cfg.token.empty()) {
        fail("token environment variable " + token_env_name + " is empty");
        return res;
      }
      cfg.auth_source = "env " + token_env_name;
    }
  }
  if (!cfg.require_token) {
    cfg.auth_source = "none";
  }

  std::string root_arg = fs_root_arg;
  if (root_arg.empty()) {
    root_arg = home_directory();
  }
  if (root_arg.empty()) {
    fail("cannot determine home directory; use --fs-root");
    return res;
  }
  std::error_code ec;
  fs::path root_path(root_arg);
  if (!root_path.is_absolute()) {
    root_path = fs::absolute(root_path, ec);
    if (ec) {
      fail("unusable root \"" + root_arg + "\": " + ec.message());
      return res;
    }
  }
  root_path = root_path.lexically_normal();
  fs::path canon;
  canon = fs::canonical(root_path, ec);
  if (ec) {
    fail("unusable root \"" + root_arg + "\": " + ec.message());
    return res;
  }
  if (!fs::is_directory(canon, ec) || ec) {
    fail("unusable root \"" + root_arg + "\": not a directory");
    return res;
  }
  {
    std::error_code dec;
    fs::directory_iterator dir_it(canon, dec);
    if (dec) {
      fail("unusable root \"" + root_arg + "\": " + dec.message());
      return res;
    }
  }
  cfg.fs_root = canon.string();

  res.ok = true;
  return res;
}
