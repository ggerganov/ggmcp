#pragma once

#include <string>
#include <vector>

namespace ggmcp {

constexpr const char* kVersion = "0.1.0";

struct Config {
    std::string host = "0.0.0.0";
    int port = 9932;
    std::string endpoint = "/mcp";
    std::string sessionPolicy = "lenient";
    bool hasInstructions = false;
    std::string instructions;
    std::string alias = "mcp";
    bool fileTools = true;
    bool bash = true;
    std::string rootDisplay;
    std::string rootReal;
    bool allowOutsideRoot = false;
    bool requireToken = false;
    bool tokenSourceGiven = false;
    std::string tokenSourceDesc;
    std::string token;
    bool hasToken = false;
    bool allowOriginGiven = false;
    std::vector<std::string> allowOrigins;
    bool strictOrigin = false;
    bool cors = true;
    bool quiet = false;
    bool allowAnyOrigin = true;
};

} // namespace ggmcp
