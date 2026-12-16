#include "ggmcp/paths.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "ggmcp/config.hpp"
#include "ggmcp/json.hpp"

namespace ggmcp {
namespace fs = std::filesystem;

std::string home_dir() {
#ifdef _WIN32
    if (const char* home = std::getenv("USERPROFILE")) {
        if (*home) return std::string(home);
    }
#endif
    if (const char* home = std::getenv("HOME")) {
        if (*home) return std::string(home);
    }
    return std::string();
}

#ifdef _WIN32
// The containment check compares '/'-separated strings; Windows hands back
// '\'. Both separators work in every Win32 path API, so normalizing to '/'
// keeps the comparison and the resolved path alike happy.
void to_slashes(std::string& text) {
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
}
#endif

PathPolicy PathPolicy::for_config(const Config& config) {
    PathPolicy policy;
    policy.confined = config.confined();
    if (!policy.confined) return policy;

    std::error_code ec;
    fs::path root = fs::weakly_canonical(fs::path(config.fs_root), ec);
    std::string text = ec ? config.fs_root : root.string();
#ifdef _WIN32
    to_slashes(text);
#endif
    if (text.empty()) text = "/";
    while (text.size() > 1 && (text.back() == '/' || text.back() == '\\')) text.pop_back();
    policy.root = text;
    return policy;
}

bool PathPolicy::contains(const std::string& canonical) const {
    if (!confined) return true;
    if (root.empty()) return false;
    if (canonical == root) return true;
    std::string prefix = root;
    if (prefix.back() != '/') prefix += '/';
    return is_prefix(canonical, prefix);
}

bool PathPolicy::resolve(const std::string& requested, bool must_exist, std::string& out,
                         std::string& error) const {
    out.clear();
    if (requested.empty()) {
        error = "path must not be empty";
        return false;
    }
    if (requested.find('\0') != std::string::npos) {
        error = "path must not hold a NUL byte";
        return false;
    }

    const fs::path wanted(requested);
    fs::path candidate = wanted;
    if (confined && wanted.is_relative()) candidate = fs::path(root) / wanted;

    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(candidate, ec);
    if (ec) {
        error = "cannot resolve \"" + requested + "\": " + ec.message();
        return false;
    }
    std::string text = canonical.string();
#ifdef _WIN32
    to_slashes(text);
#endif

    if (confined && !contains(text)) {
        error = "\"" + requested + "\" is outside the root \"" + root + "\"";
        return false;
    }

    if (must_exist) {
        const fs::file_status status = fs::status(canonical, ec);
        if (ec) {
            error = "cannot open \"" + requested + "\": " + ec.message();
            return false;
        }
        if (fs::is_directory(status)) {
            error = "\"" + requested + "\" is a directory";
            return false;
        }
        if (!fs::is_regular_file(status)) {
            error = "\"" + requested + "\" is not a file";
            return false;
        }
    }

    out = text;
    return true;
}

bool read_file(const std::string& path, std::string& out, std::string& error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot read \"" + path + "\"";
        return false;
    }
    std::ostringstream body;
    body << in.rdbuf();
    if (in.bad()) {
        error = "cannot read \"" + path + "\"";
        return false;
    }
    out = body.str();
    return true;
}

bool create_parent_dirs(const std::string& path, std::string& error) {
    const fs::path parent = fs::path(path).parent_path();
    if (parent.empty()) return true;

    std::error_code ec;
    if (fs::is_directory(parent, ec)) return true;

    fs::create_directories(parent, ec);
    const std::error_code written = ec;
    ec.clear();
    if (written || !fs::is_directory(parent, ec)) {
        error = "cannot create the directory \"" + parent.string() + "\"" +
                (written ? ": " + written.message() : std::string());
        return false;
    }
    return true;
}

namespace {

std::string random_suffix() {
    static std::mt19937_64 generator(std::random_device{}() ^
                                     static_cast<std::uint64_t>(
                                         std::chrono::steady_clock::now().time_since_epoch().count()));
    static std::mutex mu;
    std::lock_guard<std::mutex> lock(mu);
    std::uniform_int_distribution<std::uint64_t> dist;
    std::ostringstream out;
    out << std::hex << dist(generator);
    return out.str();
}

int get_pid() {
#ifdef _WIN32
    return ::_getpid();
#else
    return static_cast<int>(::getpid());
#endif
}

// The descriptor API under two names: the CRT prefixes its own with an
// underscore. Everything below goes through these.
int sys_open(const char* path, int flags, int mode) {
#ifdef _WIN32
    return ::_open(path, flags, mode);
#else
    return ::open(path, flags, mode);
#endif
}

void sys_close(int fd) {
#ifdef _WIN32
    ::_close(fd);
#else
    ::close(fd);
#endif
}

int sys_unlink(const char* path) {
#ifdef _WIN32
    return ::_unlink(path);
#else
    return ::unlink(path);
#endif
}

bool write_all(int fd, const std::string& data, std::string& error) {
    std::size_t offset = 0;
    while (offset < data.size()) {
#ifndef _WIN32
        const ssize_t written = ::write(fd, data.data() + offset, data.size() - offset);
#else
        const int written =
            ::_write(fd, data.data() + offset, static_cast<unsigned int>(data.size() - offset));
#endif
        if (written < 0) {
            if (errno == EINTR) continue;
            error = std::string("write failed: ") + std::strerror(errno);
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

#ifndef _WIN32
constexpr int kFileMode = S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH;
constexpr int kBinaryFlag = 0;
#else
constexpr int kFileMode = _S_IREAD | _S_IWRITE;
// The CRT would otherwise translate every \n into \r\n on the way out.
constexpr int kBinaryFlag = O_BINARY;
#endif

}  // namespace

bool write_file(const std::string& path, const std::string& data, std::string& error) {
    if (!create_parent_dirs(path, error)) return false;

    const fs::path target(path);
    std::error_code ec;
    if (fs::is_directory(target, ec)) {
        error = "\"" + path + "\" is a directory";
        return false;
    }

    const fs::path temp =
        target.parent_path() / ("ggmcp-tmp-" + target.filename().string() + "." +
                                std::to_string(static_cast<long>(get_pid())) + "." +
                                random_suffix());

#ifdef _WIN32
    const std::string temp_str = temp.u8string();
#else
    const std::string& temp_str = temp.string();
#endif
    const int fd = sys_open(temp_str.c_str(), O_WRONLY | O_CREAT | O_EXCL | kBinaryFlag,
                            kFileMode);
    if (fd < 0) {
        error = "cannot write \"" + path + "\": " + std::strerror(errno);
        return false;
    }

    bool ok = write_all(fd, data, error);
#ifndef _WIN32
    const bool synced = ::fsync(fd) == 0;
#else
    const bool synced = ::_commit(fd) == 0;
#endif
    if (!synced) {
        error = std::string("write failed: ") + std::strerror(errno);
        ok = false;
    }
    sys_close(fd);
    if (!ok) {
        sys_unlink(temp_str.c_str());
        return false;
    }

#ifdef _WIN32
    // std::filesystem::rename replaces an existing target on Windows; the CRT
    // rename() refuses to.
    std::error_code ren;
    fs::rename(temp, path, ren);
    if (ren) {
        error = "cannot replace \"" + path + "\": " + ren.message();
        sys_unlink(temp_str.c_str());
        return false;
    }
#else
    if (::rename(temp_str.c_str(), path.c_str()) != 0) {
        error = "cannot replace \"" + path + "\": " + std::strerror(errno);
        sys_unlink(temp_str.c_str());
        return false;
    }
#endif
    return true;
}

bool append_file(const std::string& path, const std::string& data, std::string& error) {
    if (!create_parent_dirs(path, error)) return false;

    std::error_code ec;
    if (fs::is_directory(fs::path(path), ec)) {
        error = "\"" + path + "\" is a directory";
        return false;
    }

    const int fd = sys_open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | kBinaryFlag, kFileMode);
    if (fd < 0) {
        error = "cannot append to \"" + path + "\": " + std::strerror(errno);
        return false;
    }
    const bool ok = write_all(fd, data, error);
    sys_close(fd);
    return ok;
}

}  // namespace ggmcp
