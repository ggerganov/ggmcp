#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>
#include <sys/types.h>
#include <pwd.h>
#include <unistd.h>

#ifdef __linux__
#include <signal.h>
#endif

#include "nlohmann/json.hpp"
#include "httplib/httplib.h"

using json = nlohmann::json;
namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct Config {
    std::string host = "0.0.0.0";
    int port = 9932;
    std::string endpoint = "/mcp";
    std::string alias = "mcp";
    std::string instructions;
    bool require_token = false;
    std::string token_env = "GGMCP_TOKEN";
    std::string token_file;
    bool token_stdin = false;
    std::string fs_root;
    bool allow_outside_root = false;
    bool no_file_tools = false;
    bool no_bash = false;
    bool strict_origin = false;
    std::vector<std::string> allow_origins;
    bool no_cors = false;
    bool quiet = false;
    std::string session_policy = "lenient"; // lenient, strict, stateless

    std::string resolved_token;
};

static void print_help() {
    std::cout << R"(Usage: ggmcp [OPTIONS]

Options:
  --host HOST           Bind address (default: 0.0.0.0)
  --port PORT           Bind port (default: 9932)
  --endpoint PATH       MCP endpoint path (default: /mcp)
  --alias ALIAS         Tool name prefix (default: mcp, empty for bare names)
  --instructions TEXT   Set instructions for MCP usage
  --require-token       Enable bearer token authorization
  --token-env NAME      Environment variable holding the token (default: GGMCP_TOKEN)
  --token-file PATH     Read token from file
  --token-stdin         Read token from stdin (first line)
  --fs-root PATH        File system root for confinement (default: $HOME)
  --allow-outside-root  Disable file confinement entirely
  --no-file-tools       Disable read/write/edit tools
  --no-bash             Disable bash tool
  --strict-origin       Enable strict origin checking (DNS rebinding protection)
  --allow-origin ORIGIN Allow specific origin (use '*' for any)
  --no-cors             Disable CORS headers
  --session-policy POL  Session policy: lenient, strict, or stateless (default: lenient)
  --quiet               Suppress startup output
  --help                Print this help and exit
  --version             Print version and exit

Environment:
  GGMCP_TOKEN           Default token source when --require-token is set
)";
}

static void print_version() {
    std::cout << "ggmcp 1.0.0\n";
}

// ---------------------------------------------------------------------------
// Utilities
// ---------------------------------------------------------------------------

static std::string generate_session_id() {
    static std::mt19937_64 rng(std::random_device{}());
    std::uniform_int_distribution<uint64_t> dist;
    std::ostringstream oss;
    oss << std::hex << dist(rng) << dist(rng);
    return oss.str();
}

static std::string get_home_dir() {
    const char* home = std::getenv("HOME");
    if (home) return home;
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return pw->pw_dir;
    return "/";
}

static std::string resolve_path(const std::string& path, const std::string& root) {
    fs::path p(path);
    if (!p.is_absolute()) {
        p = fs::path(root) / p;
    }
    return p.lexically_normal().string();
}

static bool is_path_contained(const std::string& path, const std::string& root) {
    try {
        fs::path resolved = fs::weakly_canonical(path);
        fs::path canonical_root = fs::weakly_canonical(root);
        auto rel = resolved.lexically_relative(canonical_root);
        return !rel.empty() && *rel.begin() != "..";
    } catch (...) {
        return false;
    }
}

static std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

static bool file_exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

// ---------------------------------------------------------------------------
// Session Management
// ---------------------------------------------------------------------------

struct Session {
    std::string id;
    std::chrono::steady_clock::time_point created;
    bool initialized = false;
};

class SessionManager {
public:
    explicit SessionManager(const std::string& policy) : policy_(policy) {}

    std::string create_session() {
        if (policy_ == "stateless") return "";
        std::lock_guard<std::mutex> lock(mutex_);
        std::string id = generate_session_id();
        sessions_[id] = Session{id, std::chrono::steady_clock::now(), false};
        return id;
    }

    bool validate_session(const std::string& id) {
        if (policy_ == "stateless") return true;
        std::lock_guard<std::mutex> lock(mutex_);
        return sessions_.find(id) != sessions_.end();
    }

    void mark_initialized(const std::string& id) {
        if (policy_ == "stateless") return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(id);
        if (it != sessions_.end()) {
            it->second.initialized = true;
        }
    }

    bool is_initialized(const std::string& id) {
        if (policy_ == "stateless") return true;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(id);
        return it != sessions_.end() && it->second.initialized;
    }

    void delete_session(const std::string& id) {
        if (policy_ == "stateless") return;
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_.erase(id);
    }

    size_t session_count() {
        std::lock_guard<std::mutex> lock(mutex_);
        return sessions_.size();
    }

private:
    std::string policy_;
    std::mutex mutex_;
    std::unordered_map<std::string, Session> sessions_;
};

// ---------------------------------------------------------------------------
// Tool Registry
// ---------------------------------------------------------------------------

using ToolHandler = std::function<json(const json&)>;

struct ToolDef {
    std::string name;
    std::string description;
    json input_schema;
    ToolHandler handler;
};

class ToolRegistry {
public:
    void register_tool(const std::string& alias, const std::string& name,
                       const std::string& description, const json& schema,
                       ToolHandler handler) {
        std::string prefixed = alias.empty() ? name : alias + "-" + name;
        tools_[prefixed] = {prefixed, description, schema, handler};
    }

    json list_tools() {
        json tools = json::array();
        for (const auto& [name, tool] : tools_) {
            tools.push_back({
                {"name", name},
                {"description", tool.description},
                {"inputSchema", tool.input_schema}
            });
        }
        return tools;
    }

    bool has_tool(const std::string& name) {
        return tools_.find(name) != tools_.end();
    }

    json call_tool(const std::string& name, const json& args, const std::string& alias) {
        auto it = tools_.find(name);
        if (it == tools_.end()) {
            // Check if it's a bare name and suggest the prefixed version
            std::string prefixed = alias.empty() ? name : alias + "-" + name;
            if (tools_.find(prefixed) != tools_.end()) {
                return {
                    {"content", json::array({{{"type", "text"}, {"text",
                        "Unknown tool '" + name + "'. This server publishes: " + prefixed}}})},
                    {"isError", true}
                };
            }
            return {
                {"content", json::array({{{"type", "text"}, {"text",
                    "Unknown tool: " + name}}})},
                {"isError", true}
            };
        }
        try {
            json result = it->second.handler(args);
            return {{"content", json::array({{{"type", "text"}, {"text", result.dump()}}})},
                    {"isError", false}};
        } catch (const std::exception& e) {
            return {
                {"content", json::array({{{"type", "text"}, {"text",
                    std::string("Tool error: ") + e.what()}}})},
                {"isError", true}
            };
        }
    }

    size_t count() const { return tools_.size(); }

private:
    std::unordered_map<std::string, ToolDef> tools_;
};

// ---------------------------------------------------------------------------
// Authorization
// ---------------------------------------------------------------------------

class Authorizer {
public:
    explicit Authorizer(const Config& config) : config_(config) {}

    bool is_enabled() const { return config_.require_token; }

    bool validate_token(const std::string& token) {
        if (!is_enabled()) return true;
        return token == config_.resolved_token;
    }

    std::string extract_token(const httplib::Request& req) {
        // Check Authorization header
        auto auth_it = req.headers.find("Authorization");
        if (auth_it != req.headers.end()) {
            const std::string& auth = auth_it->second;
            if (auth.substr(0, 7) == "Bearer ") {
                return auth.substr(7);
            }
        }

        // Check query parameter
        if (req.has_param("token")) {
            return req.get_param_value("token");
        }

        return "";
    }

private:
    const Config& config_;
};

// ---------------------------------------------------------------------------
// CORS Handler
// ---------------------------------------------------------------------------

class CorsHandler {
public:
    explicit CorsHandler(const Config& config) : config_(config) {}

    bool is_origin_allowed(const std::string& origin) {
        if (config_.no_cors) return false;
        if (!config_.strict_origin) return true; // Allow all by default

        for (const auto& allowed : config_.allow_origins) {
            if (allowed == "*" || allowed == origin) {
                return true;
            }
        }
        return false;
    }

    void add_cors_headers(httplib::Response& res, const std::string& origin) {
        if (config_.no_cors) return;

        res.set_header("Access-Control-Allow-Origin", "*");
        res.set_header("Access-Control-Allow-Methods", "GET, POST, DELETE, OPTIONS");
        res.set_header("Access-Control-Allow-Headers",
                       "Content-Type, Authorization, Mcp-Session-Id");
        res.set_header("Access-Control-Expose-Headers", "Mcp-Session-Id");
    }

private:
    const Config& config_;
};

// ---------------------------------------------------------------------------
// MCP Server
// ---------------------------------------------------------------------------

class MCPServer {
public:
    explicit MCPServer(const Config& config)
        : config_(config),
          sessions_(config.session_policy),
          authorizer_(config),
          cors_(config) {
        register_tools();
    }

    void setup_routes(httplib::Server& server) {
        // Health endpoint
        server.Get("/health", [this](const httplib::Request& req, httplib::Response& res) {
            handle_health(req, res);
        });

        // Index page
        server.Get("/", [this](const httplib::Request& req, httplib::Response& res) {
            handle_index(req, res);
        });

        // MCP endpoint
        server.Post(config_.endpoint, [this](const httplib::Request& req, httplib::Response& res) {
            handle_mcp_post(req, res);
        });

        server.Get(config_.endpoint, [this](const httplib::Request& req, httplib::Response& res) {
            res.status = 405;
            res.set_content("Method Not Allowed", "text/plain");
        });

        server.Delete(config_.endpoint, [this](const httplib::Request& req, httplib::Response& res) {
            handle_mcp_delete(req, res);
        });

        // CORS preflight
        server.Options(R"(.*)", [this](const httplib::Request& req, httplib::Response& res) {
            handle_options(req, res);
        });
    }

private:
    Config config_;
    SessionManager sessions_;
    Authorizer authorizer_;
    CorsHandler cors_;
    ToolRegistry tools_;

    // -----------------------------------------------------------------------
    // Tool Registration
    // -----------------------------------------------------------------------

    void register_tools() {
        const std::string& alias = config_.alias;

        // Always-on tools
        {
            json schema = json::object();
            schema["type"] = "object";
            json properties = json::object();
            properties["name"] = {{"type", "string"}, {"description", "Who to greet"}};
            properties["loud"] = {{"type", "boolean"}, {"description", "Shout the greeting"}};
            schema["properties"] = properties;
            tools_.register_tool(alias, "hello", "Greet someone", schema,
                [this](const json& args) { return tool_hello(args); });
        }

        {
            json schema = json::object();
            schema["type"] = "object";
            json properties = json::object();
            properties["message"] = {{"type", "string"}, {"description", "What to send back"}};
            schema["properties"] = properties;
            tools_.register_tool(alias, "echo", "Return a message unchanged", schema,
                [this](const json& args) { return tool_echo(args); });
        }

        {
            json schema = json::object();
            schema["type"] = "object";
            schema["properties"] = json::object();
            tools_.register_tool(alias, "utc_now", "Return current UTC time as ISO-8601 and epoch millis", schema,
                [this](const json& args) { return tool_utc_now(args); });
        }

        {
            json schema = json::object();
            schema["type"] = "object";
            schema["properties"] = json::object();
            tools_.register_tool(alias, "whoami", "Describe the live session", schema,
                [this](const json& args) { return tool_whoami(args); });
        }

        // File tools (disabled with --no-file-tools)
        if (!config_.no_file_tools) {
            {
                json schema = json::object();
                schema["type"] = "object";
                json properties = json::object();
                properties["path"] = {{"type", "string"}, {"description", "File path"}};
                properties["offset"] = {{"type", "integer"}, {"description", "First line to read"}};
                properties["limit"] = {{"type", "integer"}, {"description", "Max lines to return"}};
                schema["properties"] = properties;
                tools_.register_tool(alias, "read", "Read a file under the root by line", schema,
                    [this](const json& args) { return tool_read(args); });
            }

            {
                json schema = json::object();
                schema["type"] = "object";
                json properties = json::object();
                properties["path"] = {{"type", "string"}, {"description", "File path"}};
                properties["content"] = {{"type", "string"}, {"description", "Content to write"}};
                properties["append"] = {{"type", "boolean"}, {"description", "Append instead of replace"}};
                schema["properties"] = properties;
                tools_.register_tool(alias, "write", "Create or replace a file", schema,
                    [this](const json& args) { return tool_write(args); });
            }

            {
                json schema = json::object();
                schema["type"] = "object";
                json properties = json::object();
                properties["path"] = {{"type", "string"}, {"description", "File path"}};

                json edit_item = json::object();
                edit_item["type"] = "object";
                json edit_props = json::object();
                edit_props["oldText"] = {{"type", "string"}};
                edit_props["newText"] = {{"type", "string"}};
                edit_item["properties"] = edit_props;
                edit_item["required"] = {"oldText", "newText"};

                json edits_schema = json::object();
                edits_schema["type"] = "array";
                edits_schema["items"] = edit_item;
                properties["edits"] = edits_schema;

                schema["properties"] = properties;
                tools_.register_tool(alias, "edit", "Replace exact text in a file", schema,
                    [this](const json& args) { return tool_edit(args); });
            }
        }

        // Bash tool (disabled with --no-bash)
        if (!config_.no_bash) {
            json schema = json::object();
            schema["type"] = "object";
            json properties = json::object();
            properties["command"] = {{"type", "string"}, {"description", "Command to run"}};
            properties["timeout"] = {{"type", "integer"}, {"description", "Timeout in seconds"}};
            schema["properties"] = properties;
            tools_.register_tool(alias, "bash", "Run a shell command", schema,
                [this](const json& args) { return tool_bash(args); });
        }
    }

    // -----------------------------------------------------------------------
    // Tool Implementations
    // -----------------------------------------------------------------------

    json tool_hello(const json& args) {
        std::string name = args.value("name", "world");
        bool loud = args.value("loud", false);
        std::string msg = "Hello, " + name + "!";
        if (loud) {
            for (auto& c : msg) c = std::toupper(c);
            msg += "!";
        }
        return {{"message", msg}};
    }

    json tool_echo(const json& args) {
        std::string message = args.at("message").get<std::string>();
        return {{"message", message}};
    }

    json tool_utc_now(const json& args) {
        auto now = std::chrono::system_clock::now();
        auto time_t_now = std::chrono::system_clock::to_time_t(now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count();

        char buf[32];
        std::tm tm_utc;
        gmtime_r(&time_t_now, &tm_utc);
        strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);

        return {{"iso8601", buf}, {"epoch_millis", ms}};
    }

    json tool_whoami(const json& args) {
        struct passwd* pw = getpwuid(getuid());
        std::string username = pw ? pw->pw_name : "unknown";
        std::string home = pw ? pw->pw_dir : "";

        return {
            {"username", username},
            {"home_directory", home},
            {"pid", static_cast<int>(getpid())},
            {"fs_root", config_.allow_outside_root ? "(unrestricted)" : config_.fs_root}
        };
    }

    std::string validate_fs_path(const std::string& requested_path) {
        if (config_.allow_outside_root) {
            return requested_path;
        }

        std::string resolved = resolve_path(requested_path, config_.fs_root);

        // Try to resolve symlinks
        try {
            fs::path p(resolved);
            if (fs::exists(p)) {
                resolved = fs::weakly_canonical(p).string();
            } else {
                resolved = fs::weakly_canonical(p.parent_path()).string() + "/" + p.filename().string();
            }
        } catch (...) {}

        if (!is_path_contained(resolved, config_.fs_root)) {
            throw std::runtime_error("Path outside root: " + requested_path);
        }

        return resolved;
    }

    json tool_read(const json& args) {
        std::string path = args.at("path").get<std::string>();
        int offset = args.value("offset", 1);
        int limit = args.value("limit", -1);

        std::string resolved = validate_fs_path(path);

        std::ifstream file(resolved, std::ios::binary);
        if (!file.is_open()) {
            throw std::runtime_error("Cannot open file: " + path);
        }

        json lines = json::array();
        std::string line;
        int current_line = 1;
        int count = 0;

        while (std::getline(file, line)) {
            if (current_line >= offset) {
                lines.push_back(line);
                count++;
                if (limit > 0 && count >= limit) break;
            }
            current_line++;
        }

        return {{"path", path}, {"lines", lines}, {"count", count}};
    }

    json tool_write(const json& args) {
        std::string path = args.at("path").get<std::string>();
        std::string content = args.at("content").get<std::string>();
        bool append = args.value("append", false);

        std::string resolved = validate_fs_path(path);

        // Check parent directory exists
        fs::path p(resolved);
        if (!fs::exists(p.parent_path())) {
            throw std::runtime_error("Parent directory does not exist: " + path);
        }

        std::ios::openmode mode = append ? (std::ios::app | std::ios::binary) : (std::ios::trunc | std::ios::binary);
        std::ofstream file(resolved, mode);
        if (!file.is_open()) {
            throw std::runtime_error("Cannot open file for writing: " + path);
        }

        file << content;
        file.close();

        return {{"path", path}, {"bytes_written", content.size()}, {"append", append}};
    }

    json tool_edit(const json& args) {
        std::string path = args.at("path").get<std::string>();
        json edits = args.at("edits");

        std::string resolved = validate_fs_path(path);

        std::ifstream file(resolved, std::ios::binary);
        if (!file.is_open()) {
            throw std::runtime_error("Cannot open file: " + path);
        }

        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string content = buffer.str();
        file.close();

        // Apply all edits (all-or-nothing)
        for (const auto& edit : edits) {
            std::string old_text = edit.at("oldText").get<std::string>();
            std::string new_text = edit.at("newText").get<std::string>();

            size_t pos = content.find(old_text);
            if (pos == std::string::npos) {
                throw std::runtime_error("Edit text not found in file: " + path);
            }

            content = content.substr(0, pos) + new_text + content.substr(pos + old_text.length());
        }

        // Write atomically
        std::string tmp_path = resolved + ".tmp";
        {
            std::ofstream tmp_file(tmp_path, std::ios::binary | std::ios::trunc);
            if (!tmp_file.is_open()) {
                throw std::runtime_error("Cannot create temporary file for: " + path);
            }
            tmp_file << content;
            tmp_file.close();
        }

        if (std::rename(tmp_path.c_str(), resolved.c_str()) != 0) {
            std::remove(tmp_path.c_str());
            throw std::runtime_error("Cannot rename temporary file to: " + path);
        }

        return {{"path", path}, {"edits_applied", edits.size()}};
    }

    json tool_bash(const json& args) {
        std::string command = args.at("command").get<std::string>();
        int timeout_sec = args.value("timeout", 60);

#ifdef _WIN32
        std::string full_cmd = "cmd.exe /c " + command;
#else
        // Use popen with proper command passing
        // Escape the command for shell by wrapping in single quotes and escaping any single quotes
        std::string escaped_cmd;
        for (char c : command) {
            if (c == '\'') {
                escaped_cmd += "'\\''";
            } else {
                escaped_cmd += c;
            }
        }
        std::string full_cmd = "/bin/sh -c '" + escaped_cmd + "'";
#endif

        // Use popen with timeout simulation
        FILE* pipe = popen(full_cmd.c_str(), "r");
        if (!pipe) {
            throw std::runtime_error("Failed to execute command");
        }

        char buffer[4096];
        std::string output;
        auto start = std::chrono::steady_clock::now();

        while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            output += buffer;
            auto elapsed = std::chrono::steady_clock::now() - start;
            if (std::chrono::duration_cast<std::chrono::seconds>(elapsed).count() >= timeout_sec) {
                pclose(pipe);
                throw std::runtime_error("Command timed out after " + std::to_string(timeout_sec) + " seconds");
            }
        }

        int status = pclose(pipe);
        int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

        return {{"stdout", output}, {"exit_code", exit_code}};
    }

    // -----------------------------------------------------------------------
    // HTTP Handlers
    // -----------------------------------------------------------------------

    bool check_auth(const httplib::Request& req, httplib::Response& res) {
        if (!authorizer_.is_enabled()) return true;

        std::string token = authorizer_.extract_token(req);
        if (authorizer_.validate_token(token)) return true;

        res.status = 401;
        res.set_header("WWW-Authenticate", "Bearer");
        res.set_content("Unauthorized", "text/plain");
        return false;
    }

    void handle_health(const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;

        json health = {
            {"status", "ok"},
            {"version", "1.0.0"},
            {"endpoint", config_.endpoint},
            {"alias", config_.alias.empty() ? "(none)" : config_.alias},
            {"session_policy", config_.session_policy},
            {"fs_root", config_.allow_outside_root ? "(unrestricted)" : config_.fs_root},
            {"tools_count", tools_.count()},
            {"active_sessions", sessions_.session_count()}
        };

        cors_.add_cors_headers(res, req.get_header_value("Origin"));
        res.set_header("Content-Type", "application/json");
        res.set_content(health.dump(), "application/json");
    }

    void handle_index(const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;

        std::string html = R"(<!DOCTYPE html>
<html>
<head><title>ggmcp</title></head>
<body>
<h1>ggmcp</h1>
<p>Model Context Protocol server</p>
<p>Endpoint: <code>)" + config_.endpoint + R"(</code></p>
<p>Tools: <code>)" + std::to_string(tools_.count()) + R"(</code></p>
</body>
</html>)";

        cors_.add_cors_headers(res, req.get_header_value("Origin"));
        res.set_header("Content-Type", "text/html");
        res.set_content(html, "text/html");
    }

    void handle_options(const httplib::Request& req, httplib::Response& res) {
        cors_.add_cors_headers(res, req.get_header_value("Origin"));
        res.status = 204;
    }

    void handle_mcp_post(const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;

        // Check origin for strict mode
        std::string origin = req.get_header_value("Origin");
        if (config_.strict_origin && !origin.empty()) {
            if (!cors_.is_origin_allowed(origin)) {
                res.status = 403;
                res.set_content("Forbidden: origin not allowed", "text/plain");
                return;
            }
        }

        // Parse JSON-RPC request
        json request;
        try {
            request = json::parse(req.body);
        } catch (const std::exception& e) {
            res.status = 200;
            res.set_header("Content-Type", "application/json");
            json error = {
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", "Parse error"}}}
            };
            res.set_content(error.dump(), "application/json");
            return;
        }

        // Check for batch (array)
        if (request.is_array()) {
            res.status = 200;
            res.set_header("Content-Type", "application/json");
            json error = {
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32600}, {"message", "Invalid request: batching not supported"}}}
            };
            res.set_content(error.dump(), "application/json");
            return;
        }

        std::string method = request.value("method", "");
        json id = request.value("id", json());
        json params = request.value("params", json::object());

        cors_.add_cors_headers(res, origin);
        res.set_header("Content-Type", "application/json");

        // Handle notifications (no id)
        bool is_notification = !request.contains("id");

        if (method == "initialize") {
            handle_initialize(params, id, res);
            return;
        }

        // All other methods require session
        std::string session_id = req.get_header_value("Mcp-Session-Id");

        if (!is_notification && !sessions_.validate_session(session_id)) {
            json error = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {{"code", -32001}, {"message", "Invalid or missing session"}}}
            };
            res.set_content(error.dump(), "application/json");
            return;
        }

        if (method == "notifications/initialized") {
            sessions_.mark_initialized(session_id);
            res.status = 202;
            res.set_content("", "text/plain");
            return;
        }

        if (method == "ping") {
            json result = {{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}};
            res.set_content(result.dump(), "application/json");
            return;
        }

        if (method == "tools/list") {
            json result = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"tools", tools_.list_tools()}}}
            };
            res.set_content(result.dump(), "application/json");
            return;
        }

        if (method == "tools/call") {
            std::string tool_name = params.value("name", "");
            json arguments = params.value("arguments", json::object());

            json tool_result = tools_.call_tool(tool_name, arguments, config_.alias);
            json result = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", tool_result}
            };
            res.set_content(result.dump(), "application/json");
            return;
        }

        if (method == "resources/list") {
            json result = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"resources", json::array()}}}
            };
            res.set_content(result.dump(), "application/json");
            return;
        }

        if (method == "prompts/list") {
            json result = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", {{"prompts", json::array()}}}
            };
            res.set_content(result.dump(), "application/json");
            return;
        }

        // Unknown method
        if (!is_notification) {
            json error = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {{"code", -32601}, {"message", "Method not found: " + method}}}
            };
            res.set_content(error.dump(), "application/json");
        } else {
            res.status = 202;
        }
    }

    void handle_initialize(const json& params, const json& id, httplib::Response& res) {
        std::string client_version = params.value("protocolVersion", "2025-06-18");

        // Negotiate version (support 2024-11-05, 2025-03-26, 2025-06-18)
        std::string negotiated_version = client_version;
        if (client_version != "2024-11-05" &&
            client_version != "2025-03-26" &&
            client_version != "2025-06-18") {
            negotiated_version = "2025-06-18"; // Default to newest
        }

        std::string session_id = sessions_.create_session();

        json result = {
            {"protocolVersion", negotiated_version},
            {"capabilities", {{"tools", {{"listChanged", false}}}}},
            {"serverInfo", {
                {"name", "ggmcp"},
                {"version", "1.0.0"},
                {"title", "ggmcp MCP Server"}
            }}
        };

        if (!config_.instructions.empty()) {
            result["instructions"] = config_.instructions;
        }

        json response = {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};

        if (!session_id.empty()) {
            res.set_header("Mcp-Session-Id", session_id);
        }

        res.set_content(response.dump(), "application/json");
    }

    void handle_mcp_delete(const httplib::Request& req, httplib::Response& res) {
        if (!check_auth(req, res)) return;

        std::string session_id = req.get_header_value("Mcp-Session-Id");
        sessions_.delete_session(session_id);

        cors_.add_cors_headers(res, req.get_header_value("Origin"));
        res.status = 200;
        res.set_content("", "text/plain");
    }
};

// ---------------------------------------------------------------------------
// Signal Handling
// ---------------------------------------------------------------------------

static std::atomic<bool> g_running{true};

void signal_handler(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_running = false;
    }
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

int main(int argc, char* argv[]) {
    Config config;

    // Parse command-line arguments
    for (int i = 1; i < argc; i++) {
        std::string arg(argv[i]);

        if (arg == "--help") {
            print_help();
            return 0;
        }
        if (arg == "--version") {
            print_version();
            return 0;
        }
        if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            config.port = std::atoi(argv[++i]);
        } else if (arg == "--endpoint" && i + 1 < argc) {
            config.endpoint = argv[++i];
        } else if (arg == "--alias" && i + 1 < argc) {
            config.alias = argv[++i];
        } else if (arg == "--instructions" && i + 1 < argc) {
            config.instructions = argv[++i];
        } else if (arg == "--require-token") {
            config.require_token = true;
        } else if (arg == "--token-env" && i + 1 < argc) {
            config.token_env = argv[++i];
        } else if (arg == "--token-file" && i + 1 < argc) {
            config.token_file = argv[++i];
        } else if (arg == "--token-stdin") {
            config.token_stdin = true;
        } else if (arg == "--fs-root" && i + 1 < argc) {
            config.fs_root = argv[++i];
        } else if (arg == "--allow-outside-root") {
            config.allow_outside_root = true;
        } else if (arg == "--no-file-tools") {
            config.no_file_tools = true;
        } else if (arg == "--no-bash") {
            config.no_bash = true;
        } else if (arg == "--strict-origin") {
            config.strict_origin = true;
        } else if (arg == "--allow-origin" && i + 1 < argc) {
            config.allow_origins.push_back(argv[++i]);
        } else if (arg == "--no-cors") {
            config.no_cors = true;
        } else if (arg == "--session-policy" && i + 1 < argc) {
            config.session_policy = argv[++i];
        } else if (arg == "--quiet") {
            config.quiet = true;
        } else {
            std::cerr << "ggmcp: unknown option: " << arg << "\n";
            return 2;
        }
    }

    // Set default fs_root
    if (config.fs_root.empty()) {
        config.fs_root = get_home_dir();
    }

    // Resolve token
    if (config.require_token) {
        if (!config.token_file.empty()) {
            std::ifstream file(config.token_file);
            if (!file.is_open()) {
                std::cerr << "ggmcp: cannot read token file: " << config.token_file << "\n";
                return 2;
            }
            std::getline(file, config.resolved_token);
        } else if (config.token_stdin) {
            std::getline(std::cin, config.resolved_token);
        } else {
            const char* token = std::getenv(config.token_env.c_str());
            if (!token) {
                std::cerr << "ggmcp: environment variable not set: " << config.token_env << "\n";
                return 2;
            }
            config.resolved_token = token;
        }

        if (config.resolved_token.empty()) {
            std::cerr << "ggmcp: token is empty\n";
            return 2;
        }
    }

    // Setup signal handlers
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif

    // Create and configure server
    MCPServer mcp_server(config);
    httplib::Server server;
    mcp_server.setup_routes(server);

    // Print startup info
    if (!config.quiet) {
        std::cerr << "ggmcp listening on " << config.host << ":" << config.port << config.endpoint << "\n";
        std::cerr << "Session policy: " << config.session_policy << "\n";
        std::cerr << "File system root: " << (config.allow_outside_root ? "(unrestricted)" : config.fs_root) << "\n";
        if (config.require_token) {
            std::cerr << "Authorization: bearer token required\n";
        }
        if (!config.alias.empty()) {
            std::cerr << "Tool alias: " << config.alias << "\n";
        }
        if (!config.instructions.empty()) {
            std::cerr << "Instructions: " << config.instructions << "\n";
        }
    }

    // Bind to port first
    if (!server.bind_to_port(config.host, config.port)) {
        std::cerr << "ggmcp: failed to bind to " << config.host << ":" << config.port << "\n";
        return 2;
    }

    // Start listening (blocks)
    server.listen_after_bind();

    return 0;
}