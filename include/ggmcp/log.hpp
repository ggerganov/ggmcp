#pragma once

#include <cstdio>
#include <mutex>
#include <string>

namespace ggmcp {

// Start-up progress on stdout, unless --quiet says otherwise.
class Log {
public:
    explicit Log(bool quiet = false) : quiet_(quiet) {}

    void line(const std::string& text) const {
        if (quiet_) return;
        std::lock_guard<std::mutex> lock(mu_);
        std::fputs(text.c_str(), stdout);
        std::fputs("\n", stdout);
        std::fflush(stdout);
    }

    void warn(const std::string& text) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::fputs(text.c_str(), stderr);
        std::fputs("\n", stderr);
        std::fflush(stderr);
    }

private:
    bool quiet_;
    mutable std::mutex mu_;
};

}  // namespace ggmcp