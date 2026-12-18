#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ggmcp {

std::string trim(const std::string& value);
std::string toLowerAscii(const std::string& value);
bool startsWith(const std::string& value, const std::string& prefix);
bool endsWith(const std::string& value, const std::string& suffix);
std::vector<std::string> split(const std::string& value, char delimiter);
std::string join(const std::vector<std::string>& values, const std::string& separator);
std::string htmlEscape(const std::string& value);
std::string stripTrailingSlashes(const std::string& value);
std::string urlDecode(const std::string& value, bool plusAsSpace = true);
std::vector<std::pair<std::string, std::string>> parseQueryString(const std::string& query);
bool constantTimeEqual(const std::string& a, const std::string& b);

std::string iso8601Utc(std::chrono::system_clock::time_point when);
std::string iso8601UtcNow();
int64_t epochMillisNow();
std::string humanDuration(int64_t seconds);

std::string homeDirectory();

} // namespace ggmcp
