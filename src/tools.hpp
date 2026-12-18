#pragma once

#include "config.hpp"
#include "json.hpp"

#include <string>
#include <vector>

namespace ggmcp {

struct ToolDef {
    std::string bare;
    std::string name;
    std::string description;
    Json inputSchema;
};

class ToolRegistry {
public:
    explicit ToolRegistry(const Config& config);
    const std::vector<ToolDef>& defs() const { return defs_; }
    std::vector<std::string> names() const;
    bool isPublished(const std::string& name) const;
    std::string bareName(const std::string& published) const;
    std::string unknownToolMessage(const std::string& name) const;

private:
    std::vector<ToolDef> defs_;
    std::string alias_;
};

struct ToolOutcome {
    bool rpcError = false;
    std::string rpcMessage;
    bool isError = false;
    std::string text;
};

ToolOutcome executeTool(const ToolRegistry& registry, const std::string& publishedName,
                        const Json& arguments, const Config& config,
                        const std::string& peerIp, const std::string& sessionId);

} // namespace ggmcp
