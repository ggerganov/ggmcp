#include "server.hpp"
#include "util.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <utility>

namespace ggmcp {

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::string version;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string peer;
};

struct HttpResponse {
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

struct RequestMeta {
    std::string rpcMethod;
    std::string toolName;
    std::string outcome = "—";
    bool rpcError = false;
    bool toolError = false;
};

namespace {

const std::string* firstHeaderPtr(const HttpRequest& req, const std::string& name) {
    for (const auto& kv : req.headers) {
        if (kv.first == name) return &kv.second;
    }
    return nullptr;
}

std::string firstHeader(const HttpRequest& req, const std::string& name) {
    const std::string* value = firstHeaderPtr(req, name);
    return value ? *value : std::string();
}

bool headerExists(const HttpRequest& req, const std::string& name) {
    return firstHeaderPtr(req, name) != nullptr;
}

std::string joinedHeader(const HttpRequest& req, const std::string& name) {
    std::string out;
    bool first = true;
    for (const auto& kv : req.headers) {
        if (kv.first != name) continue;
        if (!first) out += ", ";
        out += kv.second;
        first = false;
    }
    return out;
}

std::string htmlTextEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

std::string reasonPhrase(int status) {
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 500: return "Internal Server Error";
    default: return "Status";
    }
}

void addHeader(HttpResponse& resp, const std::string& name, const std::string& value) {
    resp.headers.emplace_back(name, value);
}

HttpResponse makeEmpty(int status) {
    HttpResponse resp;
    resp.status = status;
    return resp;
}

HttpResponse makePlain(int status, const std::string& body) {
    HttpResponse resp;
    resp.status = status;
    resp.headers.emplace_back("Content-Type", "text/plain; charset=utf-8");
    resp.body = body;
    return resp;
}

HttpResponse makeJson(int status, const Json& value) {
    HttpResponse resp;
    resp.status = status;
    resp.headers.emplace_back("Content-Type", "application/json");
    resp.body = value.dump();
    return resp;
}

HttpResponse makeHtml(int status, const std::string& html) {
    HttpResponse resp;
    resp.status = status;
    resp.headers.emplace_back("Content-Type", "text/html; charset=utf-8");
    resp.body = html;
    return resp;
}

bool sendResponse(Socket socket, const HttpResponse& resp) {
    std::ostringstream out;
    out << "HTTP/1.1 " << resp.status << " " << reasonPhrase(resp.status) << "\r\n";
    for (const auto& kv : resp.headers) {
        out << kv.first << ": " << kv.second << "\r\n";
    }
    out << "Content-Length: " << resp.body.size() << "\r\n";
    out << "Connection: close\r\n\r\n";
    std::string head = out.str();
    if (!sendAll(socket, head.data(), head.size())) return false;
    if (!resp.body.empty()) {
        return sendAll(socket, resp.body.data(), resp.body.size());
    }
    return true;
}

bool readMore(Socket fd, std::string& buffer) {
    char chunk[16384];
    int n = recvSome(fd, chunk, sizeof(chunk));
    if (n <= 0) return false;
    buffer.append(chunk, static_cast<size_t>(n));
    return true;
}

enum class ReadStatus { Ok, Closed, Bad };

ReadStatus readHttpRequest(Socket fd, HttpRequest& req, std::string& error) {
    std::string buffer;
    size_t headerEnd = std::string::npos;
    size_t headerLength = 0;
    while (headerEnd == std::string::npos) {
        size_t pos = buffer.find("\r\n\r\n");
        if (pos != std::string::npos) {
            headerEnd = pos;
            headerLength = pos + 4;
            break;
        }
        pos = buffer.find("\n\n");
        if (pos != std::string::npos) {
            headerEnd = pos;
            headerLength = pos + 2;
            break;
        }
        if (buffer.size() > 128 * 1024) {
            error = "request headers too large";
            return ReadStatus::Bad;
        }
        if (!readMore(fd, buffer)) return ReadStatus::Closed;
    }

    std::string headerBlock = buffer.substr(0, headerEnd);
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= headerBlock.size()) {
        size_t newline = headerBlock.find('\n', start);
        std::string line = newline == std::string::npos ? headerBlock.substr(start)
                                                        : headerBlock.substr(start, newline - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        if (newline == std::string::npos) break;
        start = newline + 1;
    }
    if (lines.empty() || lines[0].empty()) {
        error = "invalid request";
        return ReadStatus::Bad;
    }
    {
        std::istringstream iss(lines[0]);
        std::string extra;
        if (!(iss >> req.method >> req.target >> req.version) || (iss >> extra)) {
            error = "invalid request line";
            return ReadStatus::Bad;
        }
    }
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (line.empty()) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            error = "invalid header";
            return ReadStatus::Bad;
        }
        std::string name = toLowerAscii(trim(line.substr(0, colon)));
        std::string value = trim(line.substr(colon + 1));
        req.headers.emplace_back(std::move(name), std::move(value));
    }

    std::string target = req.target;
    std::string pathAndQuery;
    if (startsWith(target, "http://") || startsWith(target, "https://")) {
        size_t scheme = target.find("://");
        size_t slash = target.find('/', scheme + 3);
        pathAndQuery = slash == std::string::npos ? "/" : target.substr(slash);
    } else {
        pathAndQuery = target;
    }
    size_t qmark = pathAndQuery.find('?');
    if (qmark == std::string::npos) {
        req.path = pathAndQuery;
        req.query.clear();
    } else {
        req.path = pathAndQuery.substr(0, qmark);
        req.query = pathAndQuery.substr(qmark + 1);
    }
    if (req.path.empty()) req.path = "/";

    std::string expect = toLowerAscii(firstHeader(req, "expect"));
    std::string transferEncoding = toLowerAscii(joinedHeader(req, "transfer-encoding"));
    bool chunked = transferEncoding.find("chunked") != std::string::npos;
    std::string contentLengthText = trim(firstHeader(req, "content-length"));
    if (!expect.empty() && expect.find("100-continue") != std::string::npos &&
        (chunked || !contentLengthText.empty())) {
        const char* interim = "HTTP/1.1 100 Continue\r\n\r\n";
        sendAll(fd, interim, std::strlen(interim));
    }

    req.body.clear();
    if (chunked) {
        size_t pos = headerLength;
        std::string decoded;
        auto readLine = [&](std::string& line) -> bool {
            for (;;) {
                size_t end = buffer.find("\r\n", pos);
                if (end != std::string::npos) {
                    line = buffer.substr(pos, end - pos);
                    pos = end + 2;
                    return true;
                }
                if (!readMore(fd, buffer)) return false;
            }
        };
        for (;;) {
            std::string sizeLine;
            if (!readLine(sizeLine)) return ReadStatus::Closed;
            size_t semi = sizeLine.find(';');
            std::string hexPart = trim(semi == std::string::npos ? sizeLine : sizeLine.substr(0, semi));
            if (hexPart.empty()) {
                error = "invalid chunk size";
                return ReadStatus::Bad;
            }
            char* endPtr = nullptr;
            errno = 0;
            unsigned long long chunkSize = std::strtoull(hexPart.c_str(), &endPtr, 16);
            if (errno != 0 || !endPtr || *endPtr != '\0') {
                error = "invalid chunk size";
                return ReadStatus::Bad;
            }
            if (chunkSize == 0) {
                for (;;) {
                    std::string trailer;
                    if (!readLine(trailer)) return ReadStatus::Closed;
                    if (trailer.empty()) break;
                }
                break;
            }
            while (buffer.size() < pos + chunkSize + 2) {
                if (!readMore(fd, buffer)) return ReadStatus::Closed;
            }
            decoded.append(buffer, pos, static_cast<size_t>(chunkSize));
            pos += static_cast<size_t>(chunkSize);
            if (buffer.compare(pos, 2, "\r\n") != 0) {
                error = "invalid chunk delimiter";
                return ReadStatus::Bad;
            }
            pos += 2;
        }
        req.body = std::move(decoded);
    } else if (!contentLengthText.empty()) {
        for (char c : contentLengthText) {
            if (c < '0' || c > '9') {
                error = "invalid Content-Length";
                return ReadStatus::Bad;
            }
        }
        char* endPtr = nullptr;
        errno = 0;
        unsigned long long length = std::strtoull(contentLengthText.c_str(), &endPtr, 10);
        if (errno != 0 || !endPtr || *endPtr != '\0') {
            error = "invalid Content-Length";
            return ReadStatus::Bad;
        }
        while (buffer.size() < headerLength + static_cast<size_t>(length)) {
            if (!readMore(fd, buffer)) return ReadStatus::Closed;
        }
        req.body.assign(buffer, headerLength, static_cast<size_t>(length));
    }
    return ReadStatus::Ok;
}

Json rpcErrorJson(const Json& id, int code, const std::string& message) {
    Json response = Json::objectValue();
    response.set("jsonrpc", Json::stringValue("2.0"));
    response.set("id", id);
    Json error = Json::objectValue();
    error.set("code", Json::integerValue(code));
    error.set("message", Json::stringValue(message));
    response.set("error", error);
    return response;
}

Json rpcResultJson(const Json& id, const Json& result) {
    Json response = Json::objectValue();
    response.set("jsonrpc", Json::stringValue("2.0"));
    response.set("id", id);
    response.set("result", result);
    return response;
}

Json extractResponseId(const Json& root) {
    if (!root.isObject()) return Json::null();
    const Json* id = root.get("id");
    if (!id) return Json::null();
    if (id->isNull() || id->isString() || id->isNumber()) return *id;
    return Json::null();
}

bool originAllowed(const Config& config, const std::string& origin, const std::string& hostHeader) {
    if (config.allowAnyOrigin) return true;
    std::string normalized = stripTrailingSlashes(trim(origin));
    for (const std::string& allowed : config.allowOrigins) {
        if (allowed == "*") return true;
        if (stripTrailingSlashes(allowed) == normalized) return true;
    }
    if (config.strictOrigin && !trim(hostHeader).empty()) {
        std::string hostOrigin = stripTrailingSlashes("http://" + trim(hostHeader));
        if (normalized == hostOrigin) return true;
    }
    return false;
}

void addGeneralCorsHeaders(HttpResponse& resp, const Config& config, const std::string& origin) {
    if (config.allowAnyOrigin) {
        addHeader(resp, "Access-Control-Allow-Origin", "*");
    } else {
        addHeader(resp, "Access-Control-Allow-Origin", origin);
        addHeader(resp, "Vary", "Origin");
    }
    addHeader(resp, "Access-Control-Expose-Headers", "Mcp-Session-Id");
}

void addPreflightHeaders(HttpResponse& resp, const Config& config, const std::string& origin,
                         const std::string& requestedHeaders) {
    addGeneralCorsHeaders(resp, config, origin);
    addHeader(resp, "Access-Control-Allow-Methods", "POST, GET, DELETE, OPTIONS");
    std::vector<std::string> headers = {"Content-Type", "Accept", "Authorization", "Mcp-Session-Id"};
    std::vector<std::string> seen;
    for (const std::string& h : headers) seen.push_back(toLowerAscii(h));
    for (const std::string& part : split(requestedHeaders, ',')) {
        std::string name = trim(part);
        if (name.empty()) continue;
        std::string lower = toLowerAscii(name);
        if (std::find(seen.begin(), seen.end(), lower) != seen.end()) continue;
        seen.push_back(lower);
        headers.push_back(name);
    }
    addHeader(resp, "Access-Control-Allow-Headers", join(headers, ", "));
    addHeader(resp, "Access-Control-Max-Age", "86400");
}

} // namespace

Server::Server(Config config)
    : config_(std::move(config)),
      tools_(config_),
      startTime_(std::chrono::system_clock::now()),
      rng_(std::random_device{}()) {}

std::string Server::generateSessionIdLocked() {
    static const char hex[] = "0123456789abcdef";
    for (;;) {
        std::string id;
        id.reserve(40);
        for (int i = 0; i < 20; ++i) {
            uint64_t value = rng_();
            uint8_t byte = static_cast<uint8_t>(value & 0xFF);
            id.push_back(hex[byte >> 4]);
            id.push_back(hex[byte & 0xF]);
        }
        if (sessions_.find(id) == sessions_.end()) return id;
    }
}

void Server::recordRequest(const std::string& httpMethod, const std::string& rpcMethod,
                           const std::string& toolName, const std::string& peerIp, int status,
                           int64_t durationMs, const std::string& outcome, bool failed) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++totalRequests_;
    if (failed) ++failedRequests_;
    if (httpMethod == "POST" && rpcMethod == "tools/call" && tools_.isPublished(toolName)) {
        ++toolCalls_;
        ++toolCallCounts_[toolName];
    }
    RequestRecord record;
    record.time = iso8601UtcNow();
    record.httpMethod = httpMethod;
    record.rpcMethod = rpcMethod;
    record.toolName = toolName;
    record.peerIp = peerIp;
    record.status = status;
    record.durationMs = durationMs;
    record.outcome = outcome.empty() ? "—" : outcome;
    history_.push_back(std::move(record));
    if (history_.size() > 10) history_.pop_front();
}

std::string Server::renderHealth() {
    size_t sessionCount = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sessionCount = sessions_.size();
    }
    Json health = Json::objectValue();
    health.set("root", Json::stringValue(config_.rootDisplay));
    health.set("policy", Json::stringValue(config_.sessionPolicy));
    health.set("alias", Json::stringValue(config_.alias));
    Json tools = Json::arrayValue();
    for (const ToolDef& def : tools_.defs()) tools.push(Json::stringValue(def.name));
    health.set("tools", std::move(tools));
    health.set("sessions", Json::integerValue(static_cast<int64_t>(sessionCount)));
    return health.dump();
}

std::string Server::renderDashboard() {
    std::deque<RequestRecord> history;
    std::unordered_map<std::string, uint64_t> counts;
    uint64_t total = 0, failed = 0, calls = 0;
    size_t sessionCount = 0;
    std::chrono::system_clock::time_point startTime;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        history = history_;
        counts = toolCallCounts_;
        total = totalRequests_;
        failed = failedRequests_;
        calls = toolCalls_;
        sessionCount = sessions_.size();
        startTime = startTime_;
    }

    auto now = std::chrono::system_clock::now();
    int64_t uptimeSeconds = std::chrono::duration_cast<std::chrono::seconds>(now - startTime).count();
    if (uptimeSeconds < 0) uptimeSeconds = 0;

    std::string listenAddress = config_.host + ":" + std::to_string(config_.port);
    std::string endpointUrl = "http://" + listenAddress + config_.endpoint;
    std::string curlUrl = "http://localhost:" + std::to_string(config_.port) + config_.endpoint;

    std::ostringstream html;
    html << "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n";
    html << "<title>ggmcp dashboard</title>\n";
    html << "<style>body{font-family:system-ui,sans-serif;margin:2rem;color:#222}"
            "table{border-collapse:collapse;margin:1rem 0}"
            "th,td{border:1px solid #ccc;padding:0.35rem 0.6rem;text-align:left}"
            "th{background:#f3f3f3}code,pre{background:#f6f6f6;padding:0.15rem 0.3rem}"
            "pre{padding:0.7rem;overflow:auto}h2{margin-top:1.8rem}</style>\n";
    html << "</head>\n<body>\n<h1>ggmcp</h1>\n";

    html << "<h2>Server</h2>\n<table>\n";
    html << "<tr><th>Version</th><td>" << htmlEscape(kVersion) << "</td></tr>\n";
    html << "<tr><th>Listen address</th><td>" << htmlEscape(listenAddress) << "</td></tr>\n";
    html << "<tr><th>Endpoint</th><td>" << htmlEscape(config_.endpoint) << "</td></tr>\n";
    html << "<tr><th>Endpoint URL</th><td>" << htmlEscape(endpointUrl) << "</td></tr>\n";
    html << "<tr><th>Session policy</th><td>" << htmlEscape(config_.sessionPolicy) << "</td></tr>\n";
    html << "<tr><th>Root</th><td>" << htmlEscape(config_.rootDisplay) << "</td></tr>\n";
    html << "<tr><th>Confinement</th><td>"
         << (config_.allowOutsideRoot ? "not confined (--allow-outside-root)" : "confined")
         << "</td></tr>\n";
    html << "<tr><th>Authorization</th><td>"
         << (config_.requireToken
                 ? "on (source: " + htmlEscape(config_.tokenSourceDesc) + ")"
                 : std::string("off"))
         << "</td></tr>\n";
    html << "<tr><th>Alias</th><td>"
         << (config_.alias.empty() ? std::string("(none)") : htmlEscape(config_.alias))
         << "</td></tr>\n";
    html << "<tr><th>Open sessions</th><td>" << sessionCount << "</td></tr>\n";
    html << "</table>\n";

    html << "<p>Health: <a href=\"/health\">/health</a></p>\n";
    html << "<h2>Uptime</h2>\n<table>\n";
    html << "<tr><th>Start time (UTC)</th><td>" << htmlEscape(iso8601Utc(startTime)) << "</td></tr>\n";
    html << "<tr><th>Uptime</th><td>" << uptimeSeconds << " seconds (" << htmlEscape(humanDuration(uptimeSeconds))
         << ")</td></tr>\n";
    html << "</table>\n";

    html << "<h2>Tools</h2>\n<table>\n<tr><th>Name</th><th>Description</th><th>Calls</th></tr>\n";
    for (const ToolDef& def : tools_.defs()) {
        uint64_t count = 0;
        auto it = counts.find(def.name);
        if (it != counts.end()) count = it->second;
        html << "<tr><td>" << htmlEscape(def.name) << "</td><td>" << htmlEscape(def.description)
             << "</td><td>" << count << "</td></tr>\n";
    }
    html << "</table>\n";

    html << "<h2>Counters</h2>\n<table>\n";
    html << "<tr><th>Total recorded requests</th><td>" << total << "</td></tr>\n";
    html << "<tr><th>Failed requests</th><td>" << failed << "</td></tr>\n";
    html << "<tr><th>Tool calls</th><td>" << calls << "</td></tr>\n";
    html << "</table>\n";

    html << "<h2>Recent requests</h2>\n<table>\n";
    html << "<tr><th>Time (UTC)</th><th>Method</th><th>JSON-RPC method</th><th>Tool</th>"
            "<th>Client IP</th><th>Status</th><th>Duration (ms)</th><th>Outcome</th></tr>\n";
    if (history.empty()) {
        html << "<tr><td colspan=\"8\">No completed requests yet.</td></tr>\n";
    } else {
        for (auto it = history.rbegin(); it != history.rend(); ++it) {
            const RequestRecord& r = *it;
            html << "<tr><td>" << htmlEscape(r.time) << "</td><td>" << htmlEscape(r.httpMethod)
                 << "</td><td>" << htmlEscape(r.rpcMethod.empty() ? std::string("—") : r.rpcMethod)
                 << "</td><td>" << htmlEscape(r.toolName.empty() ? std::string("—") : r.toolName)
                 << "</td><td>" << htmlEscape(r.peerIp) << "</td><td>" << r.status
                 << "</td><td>" << r.durationMs << "</td><td>"
                 << htmlEscape(r.outcome.empty() ? std::string("—") : r.outcome)
                 << "</td></tr>\n";
        }
    }
    html << "</table>\n";

    html << "<h2>Curl example</h2>\n<pre>";
    html << "curl -s " << htmlTextEscape(curlUrl)
         << " -H 'Content-Type: application/json' -H 'Accept: application/json' -d '"
         << htmlTextEscape("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"curl\",\"version\":\"0\"}}}")
         << "'";
    html << "</pre>\n";
    html << "</body>\n</html>\n";
    return html.str();
}

bool Server::isAuthorized(const HttpRequest& req) const {
    if (!config_.requireToken) return true;
    std::string auth = firstHeader(req, "authorization");
    if (!auth.empty()) {
        std::string trimmed = trim(auth);
        std::string lower = toLowerAscii(trimmed);
        if (startsWith(lower, "bearer ")) {
            std::string token = trim(trimmed.substr(7));
            if (constantTimeEqual(token, config_.token)) return true;
        }
    }
    for (const auto& kv : parseQueryString(req.query)) {
        if (kv.first == "token" || kv.first == "access_token") {
            if (constantTimeEqual(kv.second, config_.token)) return true;
        }
    }
    return false;
}

void Server::handleMcpDelete(const HttpRequest& req, HttpResponse& resp, RequestMeta& meta) {
    meta.rpcMethod.clear();
    meta.toolName.clear();
    if (config_.sessionPolicy == "stateless") {
        resp = makeEmpty(405);
        addHeader(resp, "Allow", "POST");
        meta.outcome = "—";
        return;
    }
    std::string sid = trim(firstHeader(req, "mcp-session-id"));
    if (sid.empty()) {
        resp = makePlain(400, "session required");
        meta.outcome = "—";
        return;
    }
    bool existed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sessions_.find(sid);
        if (it != sessions_.end()) {
            sessions_.erase(it);
            existed = true;
        }
    }
    if (!existed) {
        resp = makePlain(404, "unknown session");
        meta.outcome = "—";
        return;
    }
    resp = makeEmpty(204);
    meta.outcome = "ok";
}

void Server::handleMcpPost(const HttpRequest& req, HttpResponse& resp, RequestMeta& meta,
                           const std::string& peerIp) {
    Json root;
    std::string parseError;
    if (!Json::parse(req.body, root, &parseError)) {
        resp = makePlain(400, "invalid JSON");
        meta.rpcMethod.clear();
        meta.toolName.clear();
        meta.outcome = "—";
        return;
    }

    if (root.isObject()) {
        const Json* methodValue = root.get("method");
        if (methodValue && methodValue->isString()) {
            meta.rpcMethod = methodValue->asString();
        } else {
            meta.rpcMethod.clear();
        }
        if (meta.rpcMethod == "tools/call") {
            const Json* params = root.get("params");
            const Json* name = params && params->isObject() ? params->get("name") : nullptr;
            meta.toolName = name && name->isString() ? name->asString() : std::string();
        } else {
            meta.toolName.clear();
        }
    } else {
        meta.rpcMethod.clear();
        meta.toolName.clear();
    }

    bool hasMethodString = false;
    std::string method;
    if (root.isObject()) {
        const Json* methodValue = root.get("method");
        if (methodValue && methodValue->isString()) {
            hasMethodString = true;
            method = methodValue->asString();
        }
    }

    std::string sid = trim(firstHeader(req, "mcp-session-id"));
    bool hasSid = !sid.empty();
    bool isInitialize = hasMethodString && method == "initialize";

    if (config_.sessionPolicy != "stateless") {
        if (config_.sessionPolicy == "strict") {
            if (!hasSid) {
                if (!isInitialize && !(hasMethodString && method == "ping")) {
                    resp = makePlain(400, "session required");
                    meta.outcome = "—";
                    return;
                }
            } else {
                bool exists = false;
                bool initialized = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    auto it = sessions_.find(sid);
                    if (it != sessions_.end()) {
                        exists = true;
                        initialized = it->second.initialized;
                    }
                }
                if (!exists) {
                    resp = makePlain(404, "unknown session");
                    meta.outcome = "—";
                    return;
                }
                if (isInitialize) {
                    Json id = extractResponseId(root);
                    resp = makeJson(200, rpcErrorJson(id, -32600,
                                                     "initialize is not allowed on an open session"));
                    meta.rpcError = true;
                    meta.outcome = "-32600";
                    return;
                }
                if (!initialized &&
                    !(hasMethodString && (method == "ping" || method == "notifications/initialized"))) {
                    resp = makePlain(400, "session is not initialized");
                    meta.outcome = "—";
                    return;
                }
            }
        } else {
            if (hasSid) {
                bool exists = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    exists = sessions_.find(sid) != sessions_.end();
                }
                if (!exists) {
                    resp = makePlain(404, "unknown session");
                    meta.outcome = "—";
                    return;
                }
                if (isInitialize) {
                    Json id = extractResponseId(root);
                    resp = makeJson(200, rpcErrorJson(id, -32600,
                                                     "initialize is not allowed on an open session"));
                    meta.rpcError = true;
                    meta.outcome = "-32600";
                    return;
                }
            }
        }
    }

    if (!root.isObject()) {
        resp = makeJson(200, rpcErrorJson(Json::null(), -32600, "invalid request"));
        meta.rpcError = true;
        meta.outcome = "-32600";
        return;
    }

    Json responseId = Json::null();
    bool idPresent = false;
    bool idValid = true;
    const Json* idValue = root.get("id");
    if (idValue) {
        idPresent = true;
        if (idValue->isNull() || idValue->isString() || idValue->isNumber()) {
            responseId = *idValue;
        } else {
            idValid = false;
        }
    }

    auto sendError = [&](int code, const std::string& message) {
        resp = makeJson(200, rpcErrorJson(responseId, code, message));
        meta.rpcError = true;
        meta.outcome = std::to_string(code);
    };

    const Json* jsonrpcValue = root.get("jsonrpc");
    if (!jsonrpcValue || !jsonrpcValue->isString() || jsonrpcValue->asString() != "2.0") {
        sendError(-32600, "invalid request");
        return;
    }
    if (!idValid) {
        responseId = Json::null();
        sendError(-32600, "invalid request");
        return;
    }
    const Json* methodValue = root.get("method");
    if (!methodValue || !methodValue->isString()) {
        sendError(-32600, "invalid request");
        return;
    }
    method = methodValue->asString();
    meta.rpcMethod = method;
    bool isNotification = !idPresent;

    if (method == "notifications/initialized") {
        if (config_.sessionPolicy != "stateless" && hasSid) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = sessions_.find(sid);
            if (it != sessions_.end()) it->second.initialized = true;
        }
        resp = makeEmpty(202);
        meta.outcome = "ok";
        return;
    }

    if (isNotification) {
        if (method == "initialize" || method == "ping" || method == "tools/list" ||
            method == "tools/call" || method == "resources/list" || method == "prompts/list") {
            resp = makeEmpty(202);
            meta.outcome = "ok";
            return;
        }
        responseId = Json::null();
        sendError(-32601, "unknown method '" + method + "'");
        return;
    }

    const Json* params = root.get("params");

    if (method == "initialize") {
        if (params && !params->isObject()) {
            sendError(-32602, "initialize params must be an object");
            return;
        }
        std::string protocolVersion = "2025-06-18";
        if (params) {
            const Json* pv = params->get("protocolVersion");
            if (pv) {
                if (!pv->isString()) {
                    sendError(-32602, "protocolVersion must be a string");
                    return;
                }
                protocolVersion = pv->asString();
            }
        }
        if (protocolVersion != "2024-11-05" && protocolVersion != "2025-03-26" &&
            protocolVersion != "2025-06-18") {
            protocolVersion = "2025-06-18";
        }
        Json result = Json::objectValue();
        result.set("protocolVersion", Json::stringValue(protocolVersion));
        Json capabilities = Json::objectValue();
        capabilities.set("tools", Json::objectValue());
        result.set("capabilities", std::move(capabilities));
        Json serverInfo = Json::objectValue();
        serverInfo.set("name", Json::stringValue("ggmcp"));
        serverInfo.set("title", Json::stringValue("ggmcp"));
        serverInfo.set("version", Json::stringValue(kVersion));
        result.set("serverInfo", std::move(serverInfo));
        if (config_.hasInstructions && !config_.instructions.empty()) {
            result.set("instructions", Json::stringValue(config_.instructions));
        }
        resp = makeJson(200, rpcResultJson(responseId, result));
        if (config_.sessionPolicy != "stateless") {
            std::string newId;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                newId = generateSessionIdLocked();
                sessions_[newId] = Session{};
            }
            addHeader(resp, "Mcp-Session-Id", newId);
        }
        meta.outcome = "ok";
        return;
    }

    if (method == "ping") {
        if (params && !params->isObject() && !params->isArray()) {
            sendError(-32602, "ping params must be an object or array");
            return;
        }
        resp = makeJson(200, rpcResultJson(responseId, Json::objectValue()));
        meta.outcome = "ok";
        return;
    }

    if (method == "tools/list") {
        if (params && !params->isObject()) {
            sendError(-32602, "tools/list params must be an object");
            return;
        }
        Json result = Json::objectValue();
        Json list = Json::arrayValue();
        for (const ToolDef& def : tools_.defs()) {
            Json tool = Json::objectValue();
            tool.set("name", Json::stringValue(def.name));
            tool.set("description", Json::stringValue(def.description));
            tool.set("inputSchema", def.inputSchema);
            list.push(std::move(tool));
        }
        result.set("tools", std::move(list));
        resp = makeJson(200, rpcResultJson(responseId, result));
        meta.outcome = "ok";
        return;
    }

    if (method == "resources/list") {
        if (params && !params->isObject()) {
            sendError(-32602, "resources/list params must be an object");
            return;
        }
        Json result = Json::objectValue();
        result.set("resources", Json::arrayValue());
        resp = makeJson(200, rpcResultJson(responseId, result));
        meta.outcome = "ok";
        return;
    }

    if (method == "prompts/list") {
        if (params && !params->isObject()) {
            sendError(-32602, "prompts/list params must be an object");
            return;
        }
        Json result = Json::objectValue();
        result.set("prompts", Json::arrayValue());
        resp = makeJson(200, rpcResultJson(responseId, result));
        meta.outcome = "ok";
        return;
    }

    if (method == "tools/call") {
        if (!params || !params->isObject()) {
            sendError(-32602, "tools/call params must be an object");
            return;
        }
        const Json* nameValue = params->get("name");
        if (!nameValue || !nameValue->isString()) {
            sendError(-32602, "tools/call requires a string 'name'");
            return;
        }
        std::string name = nameValue->asString();
        meta.toolName = name;
        if (!tools_.isPublished(name)) {
            sendError(-32602, tools_.unknownToolMessage(name));
            return;
        }
        const Json* argumentsValue = params->get("arguments");
        Json arguments = Json::objectValue();
        if (argumentsValue && !argumentsValue->isNull()) {
            if (!argumentsValue->isObject()) {
                sendError(-32602, "tools/call 'arguments' must be an object");
                return;
            }
            arguments = *argumentsValue;
        }
        std::string toolSessionId =
            (config_.sessionPolicy != "stateless" && hasSid) ? sid : std::string();
        ToolOutcome outcome;
        try {
            outcome = executeTool(tools_, name, arguments, config_, peerIp, toolSessionId);
        } catch (...) {
            sendError(-32603, "internal error");
            return;
        }
        if (outcome.rpcError) {
            sendError(-32602, outcome.rpcMessage);
            return;
        }
        Json result = Json::objectValue();
        Json content = Json::arrayValue();
        Json block = Json::objectValue();
        block.set("type", Json::stringValue("text"));
        block.set("text", Json::stringValue(outcome.text));
        content.push(std::move(block));
        result.set("content", std::move(content));
        result.set("isError", Json::booleanValue(outcome.isError));
        resp = makeJson(200, rpcResultJson(responseId, result));
        meta.toolError = outcome.isError;
        meta.outcome = outcome.isError ? "isError" : "ok";
        return;
    }

    sendError(-32601, "unknown method '" + method + "'");
}

void Server::handleConnection(Socket socket, const std::string& peerIp) {
    auto start = std::chrono::steady_clock::now();
    HttpRequest req;
    std::string readError;
    ReadStatus status = readHttpRequest(socket, req, readError);
    if (status == ReadStatus::Closed) return;
    if (status == ReadStatus::Bad) {
        HttpResponse resp = makePlain(400, readError.empty() ? "invalid request" : readError);
        sendResponse(socket, resp);
        return;
    }
    req.peer = peerIp;

    bool isEndpoint = req.path == config_.endpoint;
    bool shouldRecord = isEndpoint && (req.method == "POST" || req.method == "DELETE");
    RequestMeta meta;
    if (shouldRecord && req.method == "POST") {
        Json root;
        if (Json::parse(req.body, root, nullptr) && root.isObject()) {
            const Json* methodValue = root.get("method");
            if (methodValue && methodValue->isString()) meta.rpcMethod = methodValue->asString();
            if (meta.rpcMethod == "tools/call") {
                const Json* params = root.get("params");
                const Json* name = params && params->isObject() ? params->get("name") : nullptr;
                if (name && name->isString()) meta.toolName = name->asString();
            }
        }
    }

    bool hasOrigin = headerExists(req, "origin");
    std::string origin = trim(firstHeader(req, "origin"));
    std::string hostHeader = firstHeader(req, "host");
    bool originOk = !hasOrigin || originAllowed(config_, origin, hostHeader);

    auto finishRecord = [&](const HttpResponse& resp) {
        if (!shouldRecord) return;
        auto end = std::chrono::steady_clock::now();
        int64_t durationMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
        bool failed = resp.status >= 400 || meta.rpcError || meta.toolError;
        recordRequest(req.method, meta.rpcMethod, meta.toolName, peerIp, resp.status,
                      durationMs, meta.outcome, failed);
    };

    if (!originOk) {
        HttpResponse resp = makePlain(403, "origin not allowed");
        finishRecord(resp);
        sendResponse(socket, resp);
        return;
    }

    bool addCors = config_.cors && hasOrigin && originOk;
    if (req.method == "OPTIONS") {
        HttpResponse resp = makeEmpty(204);
        if (addCors) {
            addPreflightHeaders(resp, config_, origin,
                                joinedHeader(req, "access-control-request-headers"));
        }
        sendResponse(socket, resp);
        return;
    }

    if (config_.requireToken && !isAuthorized(req)) {
        HttpResponse resp = makePlain(401, "unauthorized");
        addHeader(resp, "WWW-Authenticate", "Bearer");
        if (addCors) addGeneralCorsHeaders(resp, config_, origin);
        finishRecord(resp);
        sendResponse(socket, resp);
        return;
    }

    HttpResponse resp;
    try {
        if (req.path == "/health") {
            if (req.method == "GET") {
                Json health;
                Json::parse(renderHealth(), health, nullptr);
                resp = makeJson(200, health);
            } else {
                resp = makeEmpty(405);
                addHeader(resp, "Allow", "GET");
            }
        } else if (req.path == "/") {
            if (req.method == "GET") {
                resp = makeHtml(200, renderDashboard());
            } else {
                resp = makeEmpty(405);
                addHeader(resp, "Allow", "GET");
            }
        } else if (isEndpoint) {
            if (req.method == "GET") {
                resp = makeEmpty(405);
                addHeader(resp, "Allow", "POST, DELETE");
            } else if (req.method == "POST") {
                handleMcpPost(req, resp, meta, peerIp);
            } else if (req.method == "DELETE") {
                handleMcpDelete(req, resp, meta);
            } else {
                resp = makeEmpty(405);
                addHeader(resp, "Allow",
                          config_.sessionPolicy == "stateless" ? "POST" : "POST, DELETE");
            }
        } else {
            resp = makePlain(404, "not found");
        }
    } catch (...) {
        resp = makePlain(500, "internal error");
        meta.outcome = "—";
        meta.rpcError = false;
        meta.toolError = false;
    }

    if (addCors) addGeneralCorsHeaders(resp, config_, origin);
    finishRecord(resp);
    sendResponse(socket, resp);
}

} // namespace ggmcp
