#pragma once

#include "config.hpp"
#include "json.hpp"
#include "net.hpp"
#include "tools.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace ggmcp {

struct HttpRequest;
struct HttpResponse;
struct RequestMeta;

class Server {
public:
    explicit Server(Config config);
    void handleConnection(Socket socket, const std::string& peerIp);
    std::vector<std::string> toolNames() const { return tools_.names(); }

private:
    struct Session {
        bool initialized = false;
    };

    struct RequestRecord {
        std::string time;
        std::string httpMethod;
        std::string rpcMethod;
        std::string toolName;
        std::string peerIp;
        int status = 0;
        int64_t durationMs = 0;
        std::string outcome;
    };

    Config config_;
    ToolRegistry tools_;
    std::chrono::system_clock::time_point startTime_;
    std::mutex mutex_;
    std::unordered_map<std::string, Session> sessions_;
    std::deque<RequestRecord> history_;
    uint64_t totalRequests_ = 0;
    uint64_t failedRequests_ = 0;
    uint64_t toolCalls_ = 0;
    std::unordered_map<std::string, uint64_t> toolCallCounts_;
    std::mt19937_64 rng_;

    std::string generateSessionIdLocked();
    void recordRequest(const std::string& httpMethod, const std::string& rpcMethod,
                       const std::string& toolName, const std::string& peerIp, int status,
                       int64_t durationMs, const std::string& outcome, bool failed);

    std::string renderHealth();
    std::string renderDashboard();
    void handleMcpPost(const HttpRequest& req, HttpResponse& resp, RequestMeta& meta,
                       const std::string& peerIp);
    void handleMcpDelete(const HttpRequest& req, HttpResponse& resp, RequestMeta& meta);
    bool isAuthorized(const HttpRequest& req) const;
};

} // namespace ggmcp
