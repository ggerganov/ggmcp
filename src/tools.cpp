#include "tools.hpp"
#include "util.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ggmcp {

namespace {

Json makeObjectSchema(Json properties, Json required) {
    Json schema = Json::objectValue();
    schema.set("type", Json::stringValue("object"));
    schema.set("properties", std::move(properties));
    if (required.isArray() && !required.array.empty()) {
        schema.set("required", std::move(required));
    }
    return schema;
}

Json stringProperty(const std::string& description) {
    Json p = Json::objectValue();
    p.set("type", Json::stringValue("string"));
    p.set("description", Json::stringValue(description));
    return p;
}

Json integerProperty(const std::string& description) {
    Json p = Json::objectValue();
    p.set("type", Json::stringValue("integer"));
    p.set("description", Json::stringValue(description));
    return p;
}

Json numberProperty(const std::string& description) {
    Json p = Json::objectValue();
    p.set("type", Json::stringValue("number"));
    p.set("description", Json::stringValue(description));
    return p;
}

Json booleanProperty(const std::string& description) {
    Json p = Json::objectValue();
    p.set("type", Json::stringValue("boolean"));
    p.set("description", Json::stringValue(description));
    return p;
}

Json requiredArray(std::initializer_list<const char*> names) {
    Json arr = Json::arrayValue();
    for (const char* name : names) arr.push(Json::stringValue(name));
    return arr;
}

Json buildHelloSchema() {
    Json props = Json::objectValue();
    props.set("name", stringProperty("Name to greet (default world)"));
    props.set("loud", booleanProperty("Uppercase the greeting"));
    return makeObjectSchema(std::move(props), requiredArray({}));
}

Json buildEchoSchema() {
    Json props = Json::objectValue();
    props.set("message", stringProperty("Message to echo"));
    return makeObjectSchema(std::move(props), requiredArray({"message"}));
}

Json buildEmptySchema() {
    return makeObjectSchema(Json::objectValue(), requiredArray({}));
}

Json buildReadSchema() {
    Json props = Json::objectValue();
    props.set("path", stringProperty("File path"));
    props.set("offset", integerProperty("First line to read, 1-based"));
    props.set("limit", integerProperty("Number of lines to read"));
    return makeObjectSchema(std::move(props), requiredArray({"path"}));
}

Json buildWriteSchema() {
    Json props = Json::objectValue();
    props.set("path", stringProperty("File path"));
    props.set("content", stringProperty("Content to write"));
    props.set("append", booleanProperty("Append instead of replacing"));
    return makeObjectSchema(std::move(props), requiredArray({"path", "content"}));
}

Json buildEditSchema() {
    Json editProps = Json::objectValue();
    editProps.set("oldText", stringProperty("Text to replace"));
    editProps.set("newText", stringProperty("Replacement text"));
    editProps.set("replace", booleanProperty("Replace every occurrence"));
    Json editSchema = makeObjectSchema(std::move(editProps), requiredArray({"oldText", "newText"}));
    Json edits = Json::objectValue();
    edits.set("type", Json::stringValue("array"));
    edits.set("items", std::move(editSchema));
    edits.set("description", Json::stringValue("Edits to apply in order"));

    Json props = Json::objectValue();
    props.set("path", stringProperty("File path"));
    props.set("edits", std::move(edits));
    return makeObjectSchema(std::move(props), requiredArray({"path", "edits"}));
}

Json buildBashSchema() {
    Json props = Json::objectValue();
    props.set("command", stringProperty("Command to run through the shell"));
    props.set("timeout", numberProperty("Timeout in seconds (default 60, max 86400)"));
    return makeObjectSchema(std::move(props), requiredArray({"command"}));
}

bool getStringArg(const Json& args, const char* key, bool required, const std::string& defaultValue,
                  std::string& out, std::string& error) {
    const Json* value = args.get(key);
    if (!value) {
        if (required) {
            error = std::string("missing required argument '") + key + "'";
            return false;
        }
        out = defaultValue;
        return true;
    }
    if (!value->isString()) {
        error = std::string("argument '") + key + "' must be a string";
        return false;
    }
    out = value->asString();
    return true;
}

bool getBoolArg(const Json& args, const char* key, bool defaultValue, bool& out, std::string& error) {
    const Json* value = args.get(key);
    if (!value) {
        out = defaultValue;
        return true;
    }
    if (!value->isBool()) {
        error = std::string("argument '") + key + "' must be a boolean";
        return false;
    }
    out = value->asBool();
    return true;
}

bool getIntegerArg(const Json& args, const char* key, bool required, int64_t defaultValue,
                   bool& present, int64_t& out, std::string& error) {
    const Json* value = args.get(key);
    if (!value) {
        if (required) {
            error = std::string("missing required argument '") + key + "'";
            return false;
        }
        present = false;
        out = defaultValue;
        return true;
    }
    if (!value->isNumber() || !value->isInteger()) {
        error = std::string("argument '") + key + "' must be an integer";
        return false;
    }
    present = true;
    out = value->asInt();
    return true;
}

bool getNumberArg(const Json& args, const char* key, bool required, double defaultValue,
                  bool& present, double& out, std::string& error) {
    const Json* value = args.get(key);
    if (!value) {
        if (required) {
            error = std::string("missing required argument '") + key + "'";
            return false;
        }
        present = false;
        out = defaultValue;
        return true;
    }
    if (!value->isNumber()) {
        error = std::string("argument '") + key + "' must be a number";
        return false;
    }
    present = true;
    out = value->asDouble();
    return true;
}

std::string normalizeComponent(const std::string& component) {
#ifdef _WIN32
    return toLowerAscii(component);
#else
    return component;
#endif
}

bool pathWithin(const fs::path& child, const fs::path& root) {
    auto ci = child.begin();
    auto ri = root.begin();
    while (ri != root.end()) {
        if (ri->empty()) {
            ++ri;
            continue;
        }
        while (ci != child.end() && ci->empty()) ++ci;
        if (ci == child.end()) return false;
        if (normalizeComponent(ci->string()) != normalizeComponent(ri->string())) return false;
        ++ci;
        ++ri;
    }
    return true;
}

bool resolveFilePath(const Config& config, const std::string& requested,
                     std::string& resolved, std::string& error) {
    if (config.allowOutsideRoot) {
        resolved = requested;
        return true;
    }
    fs::path input(requested);
    fs::path current;
    if (input.is_absolute()) {
        fs::path rootPath = input.root_path();
        std::error_code ec;
        fs::path canonicalRoot = fs::canonical(rootPath, ec);
        current = ec ? rootPath : canonicalRoot;
    } else {
        current = fs::path(config.rootReal);
    }
    fs::path relative = input.is_absolute() ? input.relative_path() : input;
    for (const auto& component : relative) {
        std::string part = component.string();
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            fs::path parent = current.parent_path();
            if (parent != current && !parent.empty()) current = parent;
            continue;
        }
        fs::path candidate = current / component;
        std::error_code ec;
        auto st = fs::symlink_status(candidate, ec);
        if (!ec && st.type() != fs::file_type::not_found) {
            std::error_code ec2;
            fs::path canonical = fs::canonical(candidate, ec2);
            if (ec2) {
                error = "path '" + requested + "' cannot be resolved";
                return false;
            }
            current = canonical;
        } else {
            current /= component;
        }
    }
    current = current.lexically_normal();
    if (!pathWithin(current, fs::path(config.rootReal))) {
        error = "path '" + requested + "' is outside the root";
        return false;
    }
    resolved = current.string();
    return true;
}

bool readAllBytes(const fs::path& path, const std::string& requested, std::string& data,
                  std::string& error) {
    std::error_code ec;
    auto st = fs::status(path, ec);
    if (ec || st.type() == fs::file_type::not_found) {
        error = "cannot read '" + requested + "': no such file or directory";
        return false;
    }
    if (st.type() == fs::file_type::directory) {
        error = "cannot read '" + requested + "': is a directory";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot read '" + requested + "': " + std::strerror(errno);
        return false;
    }
    data.clear();
    char buffer[8192];
    while (in) {
        in.read(buffer, sizeof(buffer));
        std::streamsize n = in.gcount();
        if (n > 0) data.append(buffer, static_cast<size_t>(n));
    }
    if (in.bad()) {
        error = "cannot read '" + requested + "': read error";
        return false;
    }
    return true;
}

void removeCreatedDirectories(const std::vector<fs::path>& created) {
    for (auto it = created.rbegin(); it != created.rend(); ++it) {
        std::error_code ec;
        fs::remove(*it, ec);
    }
}

bool ensureParentDirectories(const fs::path& target, const std::string& requested,
                             std::vector<fs::path>& created, std::string& error) {
    fs::path parent = target.parent_path();
    if (parent.empty()) return true;
    std::vector<fs::path> missing;
    fs::path current = parent;
    while (!current.empty()) {
        std::error_code ec;
        auto st = fs::status(current, ec);
        if (!ec && st.type() != fs::file_type::not_found) {
            if (st.type() != fs::file_type::directory) {
                error = "cannot write '" + requested + "': parent path is not a directory";
                removeCreatedDirectories(created);
                return false;
            }
            break;
        }
        missing.push_back(current);
        fs::path next = current.parent_path();
        if (next == current) break;
        current = next;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        std::error_code ec;
        if (fs::create_directory(*it, ec)) {
            created.push_back(*it);
        } else if (ec) {
            error = "cannot create directory for '" + requested + "': " + ec.message();
            removeCreatedDirectories(created);
            return false;
        }
    }
    return true;
}

std::string temporaryName(const fs::path& parent) {
    static std::atomic<uint64_t> counter{0};
    uint64_t n = ++counter;
#ifdef _WIN32
    unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    std::ostringstream name;
    name << ".ggmcp-tmp-" << pid << "-" << n;
    return (parent / name.str()).string();
}

bool atomicWriteFile(const fs::path& target, const std::string& requested,
                     const std::string& content, std::string& error) {
    std::vector<fs::path> created;
    if (!ensureParentDirectories(target, requested, created, error)) return false;

    std::error_code ec;
    auto st = fs::status(target, ec);
    if (!ec && st.type() == fs::file_type::directory) {
        error = "cannot write '" + requested + "': is a directory";
        removeCreatedDirectories(created);
        return false;
    }

    fs::path parent = target.parent_path();
    if (parent.empty()) parent = fs::path(".");
    std::string temp = temporaryName(parent);
    for (int attempt = 0; attempt < 100; ++attempt) {
        std::error_code existsEc;
        if (!fs::exists(temp, existsEc)) break;
        temp = temporaryName(parent);
    }
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot write '" + requested + "': cannot create temporary file";
        removeCreatedDirectories(created);
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) {
        out.close();
        std::error_code rmEc;
        fs::remove(temp, rmEc);
        error = "cannot write '" + requested + "': write failed";
        removeCreatedDirectories(created);
        return false;
    }
    out.close();
    if (!out) {
        std::error_code rmEc;
        fs::remove(temp, rmEc);
        error = "cannot write '" + requested + "': close failed";
        removeCreatedDirectories(created);
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExW(fs::path(temp).wstring().c_str(), target.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code rmEc;
        fs::remove(temp, rmEc);
        error = "cannot replace '" + requested + "': " +
                std::system_category().message(static_cast<int>(GetLastError()));
        removeCreatedDirectories(created);
        return false;
    }
#else
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        int savedErrno = errno;
        std::error_code rmEc;
        fs::remove(temp, rmEc);
        error = "cannot replace '" + requested + "': " + std::strerror(savedErrno);
        removeCreatedDirectories(created);
        return false;
    }
#endif
    return true;
}

bool appendFile(const fs::path& target, const std::string& requested,
                const std::string& content, std::string& error) {
    std::vector<fs::path> created;
    if (!ensureParentDirectories(target, requested, created, error)) return false;

    std::error_code ec;
    auto st = fs::status(target, ec);
    if (!ec && st.type() == fs::file_type::directory) {
        error = "cannot write '" + requested + "': is a directory";
        removeCreatedDirectories(created);
        return false;
    }

#ifdef _WIN32
    std::ofstream out(target, std::ios::binary | std::ios::app);
    if (!out) {
        error = "cannot write '" + requested + "': " + std::strerror(errno);
        removeCreatedDirectories(created);
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!out) {
        error = "cannot write '" + requested + "': write failed";
        removeCreatedDirectories(created);
        return false;
    }
    out.close();
    if (!out) {
        error = "cannot write '" + requested + "': close failed";
        removeCreatedDirectories(created);
        return false;
    }
#else
    int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        error = "cannot write '" + requested + "': " + std::strerror(errno);
        removeCreatedDirectories(created);
        return false;
    }
    size_t offset = 0;
    bool ok = true;
    while (offset < content.size()) {
        ssize_t n = ::write(fd, content.data() + offset, content.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        offset += static_cast<size_t>(n);
    }
    int savedErrno = errno;
    if (::close(fd) != 0 && ok) {
        ok = false;
        savedErrno = errno;
    }
    if (!ok) {
        error = "cannot write '" + requested + "': " + std::strerror(savedErrno);
        removeCreatedDirectories(created);
        return false;
    }
#endif
    return true;
}

struct BashResult {
    bool timedOut = false;
    int exitCode = 0;
    std::string out;
    std::string err;
    bool spawnError = false;
    std::string error;
};

#ifdef _WIN32

std::string windowsErrorText(DWORD code) {
    return std::system_category().message(static_cast<int>(code));
}

void drainPipeWindows(HANDLE pipe, std::string& out, bool& open) {
    if (!open) return;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_INVALID_HANDLE) {
                open = false;
            }
            return;
        }
        if (available == 0) return;
        char buffer[4096];
        DWORD want = available < sizeof(buffer) ? available : static_cast<DWORD>(sizeof(buffer));
        DWORD got = 0;
        if (!ReadFile(pipe, buffer, want, &got, nullptr) || got == 0) {
            open = false;
            return;
        }
        out.append(buffer, got);
    }
}

BashResult runBashWindows(const std::string& command, double timeoutSeconds) {
    BashResult result;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outRead = nullptr, outWrite = nullptr;
    HANDLE errRead = nullptr, errWrite = nullptr;
    if (!CreatePipe(&outRead, &outWrite, &sa, 0) ||
        !CreatePipe(&errRead, &errWrite, &sa, 0)) {
        DWORD err = GetLastError();
        if (outRead) CloseHandle(outRead);
        if (outWrite) CloseHandle(outWrite);
        if (errRead) CloseHandle(errRead);
        if (errWrite) CloseHandle(errWrite);
        result.spawnError = true;
        result.error = "cannot run command: " + windowsErrorText(err);
        return result;
    }
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nul == INVALID_HANDLE_VALUE) {
        CloseHandle(outRead); CloseHandle(outWrite);
        CloseHandle(errRead); CloseHandle(errWrite);
        result.spawnError = true;
        result.error = "cannot run command: cannot open NUL device";
        return result;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    std::wstring cmdline = L"cmd.exe /c " + std::wstring(command.begin(), command.end());
    std::vector<wchar_t> mutableLine(cmdline.begin(), cmdline.end());
    mutableLine.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = outWrite;
    si.hStdError = errWrite;

    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessW(nullptr, mutableLine.data(), nullptr, nullptr, TRUE,
                                  CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(outWrite);
    CloseHandle(errWrite);
    CloseHandle(nul);
    if (!created) {
        DWORD err = GetLastError();
        if (job) CloseHandle(job);
        CloseHandle(outRead);
        CloseHandle(errRead);
        result.spawnError = true;
        result.error = "cannot run command: " + windowsErrorText(err);
        return result;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);

    auto start = std::chrono::steady_clock::now();
    auto deadline = start + std::chrono::duration<double>(timeoutSeconds);
    bool outOpen = true, errOpen = true, childDone = false;
    auto drainDeadline = deadline;
    bool draining = false;
    DWORD exitCode = 0;

    for (;;) {
        drainPipeWindows(outRead, result.out, outOpen);
        drainPipeWindows(errRead, result.err, errOpen);
        if (!childDone) {
            DWORD wait = WaitForSingleObject(pi.hProcess, 0);
            if (wait == WAIT_OBJECT_0) {
                GetExitCodeProcess(pi.hProcess, &exitCode);
                childDone = true;
            }
        }
        auto now = std::chrono::steady_clock::now();
        if (!childDone && now >= deadline) {
            result.timedOut = true;
            if (job) TerminateJobObject(job, 1);
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            GetExitCodeProcess(pi.hProcess, &exitCode);
            childDone = true;
            draining = true;
            drainDeadline = now + std::chrono::milliseconds(200);
        }
        if (childDone && !outOpen && !errOpen) break;
        if (draining && now >= drainDeadline) break;
        if (childDone && !draining) {
            // Wait for pipes to close; if a child holds them open, keep waiting briefly.
            if (now >= deadline) {
                draining = true;
                drainDeadline = now + std::chrono::milliseconds(200);
            }
        }
        Sleep(5);
    }

    CloseHandle(outRead);
    CloseHandle(errRead);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);

    result.exitCode = result.timedOut ? 124 : static_cast<int>(exitCode);
    return result;
}

#else

void readAvailable(int fd, std::string& out, bool& open, bool& eof) {
    if (!open) return;
    char buffer[4096];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n > 0) {
            out.append(buffer, static_cast<size_t>(n));
        } else if (n == 0) {
            open = false;
            eof = true;
            return;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            open = false;
            eof = true;
            return;
        }
    }
}

BashResult runBashPosix(const std::string& command, double timeoutSeconds) {
    BashResult result;
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (pipe(outPipe) != 0 || pipe(errPipe) != 0) {
        int saved = errno;
        if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
        if (errPipe[0] >= 0) { close(errPipe[0]); close(errPipe[1]); }
        result.spawnError = true;
        result.error = std::string("cannot run command: ") + std::strerror(saved);
        return result;
    }
    pid_t pid = fork();
    if (pid < 0) {
        int saved = errno;
        close(outPipe[0]); close(outPipe[1]);
        close(errPipe[0]); close(errPipe[1]);
        result.spawnError = true;
        result.error = std::string("cannot run command: ") + std::strerror(saved);
        return result;
    }
    if (pid == 0) {
        setpgid(0, 0);
        close(outPipe[0]);
        close(errPipe[0]);
        if (dup2(outPipe[1], STDOUT_FILENO) < 0 || dup2(errPipe[1], STDERR_FILENO) < 0) _exit(127);
        close(outPipe[1]);
        close(errPipe[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    setpgid(pid, pid);
    close(outPipe[1]);
    close(errPipe[1]);
    int outFd = outPipe[0];
    int errFd = errPipe[0];
    int flagsOut = fcntl(outFd, F_GETFL, 0);
    if (flagsOut >= 0) fcntl(outFd, F_SETFL, flagsOut | O_NONBLOCK);
    int flagsErr = fcntl(errFd, F_GETFL, 0);
    if (flagsErr >= 0) fcntl(errFd, F_SETFL, flagsErr | O_NONBLOCK);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeoutSeconds);
    bool outOpen = true, errOpen = true;
    bool childDone = false;
    int status = 0;
    auto drainDeadline = deadline;
    bool draining = false;

    for (;;) {
        bool eof = false;
        readAvailable(outFd, result.out, outOpen, eof);
        readAvailable(errFd, result.err, errOpen, eof);
        if (!childDone) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) childDone = true;
            else if (r < 0 && errno != EINTR) childDone = true;
        }
        auto now = std::chrono::steady_clock::now();
        if (!childDone && now >= deadline) {
            result.timedOut = true;
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            for (;;) {
                pid_t r = waitpid(pid, &status, 0);
                if (r == pid || (r < 0 && errno != EINTR)) break;
            }
            childDone = true;
            draining = true;
            drainDeadline = now + std::chrono::milliseconds(200);
        }
        if (childDone && !outOpen && !errOpen) break;
        if (draining && now >= drainDeadline) break;
        if (childDone && !draining && now >= deadline) {
            draining = true;
            drainDeadline = now + std::chrono::milliseconds(200);
        }
        int waitMs = 20;
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining > 0 && remaining < waitMs) waitMs = static_cast<int>(remaining);
        if (remaining <= 0) waitMs = 0;
        struct pollfd fds[2];
        int count = 0;
        if (outOpen) {
            fds[count].fd = outFd;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            ++count;
        }
        if (errOpen) {
            fds[count].fd = errFd;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            ++count;
        }
        if (count > 0) {
            int pr = poll(fds, static_cast<nfds_t>(count), waitMs);
            if (pr < 0 && errno != EINTR) {
                // fall through; next iteration reads and exits
            }
        } else {
            struct timespec ts{0, 5000000};
            nanosleep(&ts, nullptr);
        }
    }
    close(outFd);
    close(errFd);
    if (result.timedOut) {
        result.exitCode = 124;
    } else if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exitCode = 128 + WTERMSIG(status);
    } else {
        result.exitCode = 1;
    }
    return result;
}

#endif

BashResult runBash(const std::string& command, double timeoutSeconds) {
#ifdef _WIN32
    return runBashWindows(command, timeoutSeconds);
#else
    return runBashPosix(command, timeoutSeconds);
#endif
}

ToolOutcome protocolError(const std::string& message) {
    ToolOutcome outcome;
    outcome.rpcError = true;
    outcome.rpcMessage = message;
    return outcome;
}

ToolOutcome toolFailure(const std::string& message) {
    ToolOutcome outcome;
    outcome.isError = true;
    outcome.text = message;
    return outcome;
}

ToolOutcome toolSuccess(const std::string& message) {
    ToolOutcome outcome;
    outcome.isError = false;
    outcome.text = message;
    return outcome;
}

ToolOutcome executeRead(const Json& args, const Config& config) {
    std::string error;
    std::string path;
    if (!getStringArg(args, "path", true, "", path, error)) return protocolError(error);
    bool hasOffset = false, hasLimit = false;
    int64_t offset = 1, limit = 0;
    if (!getIntegerArg(args, "offset", false, 1, hasOffset, offset, error)) return protocolError(error);
    if (!getIntegerArg(args, "limit", false, 0, hasLimit, limit, error)) return protocolError(error);
    if (offset < 1) return toolFailure("read offset must be at least 1");
    if (hasLimit && limit < 0) return toolFailure("read limit must not be negative");

    std::string resolved;
    if (!resolveFilePath(config, path, resolved, error)) return toolFailure(error);
    std::string data;
    if (!readAllBytes(resolved, path, data, error)) return toolFailure(error);

    std::string out;
    int64_t lineNumber = 1;
    size_t pos = 0;
    int64_t returned = 0;
    while (pos < data.size()) {
        size_t newline = data.find('\n', pos);
        size_t end = newline == std::string::npos ? data.size() : newline + 1;
        if (lineNumber >= offset && (!hasLimit || returned < limit)) {
            if (hasLimit && returned >= limit) break;
            out.append(data, pos, end - pos);
            ++returned;
        }
        if (lineNumber >= offset && hasLimit && returned >= limit) break;
        ++lineNumber;
        pos = end;
    }
    return toolSuccess(out);
}

ToolOutcome executeWrite(const Json& args, const Config& config) {
    std::string error;
    std::string path, content;
    bool append = false;
    if (!getStringArg(args, "path", true, "", path, error)) return protocolError(error);
    if (!getStringArg(args, "content", true, "", content, error)) return protocolError(error);
    if (!getBoolArg(args, "append", false, append, error)) return protocolError(error);

    std::string resolved;
    if (!resolveFilePath(config, path, resolved, error)) return toolFailure(error);
    bool ok = append ? appendFile(resolved, path, content, error)
                     : atomicWriteFile(resolved, path, content, error);
    if (!ok) return toolFailure(error);
    std::ostringstream oss;
    oss << (append ? "appended " : "wrote ") << content.size() << " bytes to '" << path << "'";
    return toolSuccess(oss.str());
}

struct EditSpec {
    std::string oldText;
    std::string newText;
    bool replace = false;
};

ToolOutcome executeEdit(const Json& args, const Config& config) {
    std::string error;
    std::string path;
    if (!getStringArg(args, "path", true, "", path, error)) return protocolError(error);
    const Json* editsValue = args.get("edits");
    if (!editsValue) return protocolError("missing required argument 'edits'");
    if (!editsValue->isArray()) return protocolError("argument 'edits' must be an array");
    std::vector<EditSpec> edits;
    for (size_t i = 0; i < editsValue->array.size(); ++i) {
        const Json& item = editsValue->array[i];
        if (!item.isObject()) return protocolError("each edit must be an object");
        const Json* oldText = item.get("oldText");
        if (!oldText) return protocolError("each edit requires 'oldText'");
        if (!oldText->isString()) return protocolError("edit 'oldText' must be a string");
        const Json* newText = item.get("newText");
        if (!newText) return protocolError("each edit requires 'newText'");
        if (!newText->isString()) return protocolError("edit 'newText' must be a string");
        bool replace = false;
        const Json* replaceValue = item.get("replace");
        if (replaceValue) {
            if (!replaceValue->isBool()) return protocolError("edit 'replace' must be a boolean");
            replace = replaceValue->asBool();
        }
        EditSpec spec;
        spec.oldText = oldText->asString();
        spec.newText = newText->asString();
        spec.replace = replace;
        edits.push_back(std::move(spec));
    }

    std::string resolved;
    if (!resolveFilePath(config, path, resolved, error)) return toolFailure(error);
    std::string content;
    if (!readAllBytes(resolved, path, content, error)) return toolFailure(error);

    for (size_t i = 0; i < edits.size(); ++i) {
        const EditSpec& edit = edits[i];
        if (edit.oldText.empty()) {
            return toolFailure("edit " + std::to_string(i + 1) + " has empty oldText for '" + path + "'");
        }
        if (edit.replace) {
            bool matched = false;
            size_t pos = 0;
            while (true) {
                size_t found = content.find(edit.oldText, pos);
                if (found == std::string::npos) break;
                content.replace(found, edit.oldText.size(), edit.newText);
                pos = found + edit.newText.size();
                matched = true;
            }
            if (!matched) {
                return toolFailure("edit " + std::to_string(i + 1) +
                                   " oldText not found in '" + path + "'");
            }
        } else {
            size_t found = content.find(edit.oldText);
            if (found == std::string::npos) {
                return toolFailure("edit " + std::to_string(i + 1) +
                                   " oldText not found in '" + path + "'");
            }
            content.replace(found, edit.oldText.size(), edit.newText);
        }
    }
    if (!edits.empty()) {
        if (!atomicWriteFile(resolved, path, content, error)) return toolFailure(error);
    }
    std::ostringstream oss;
    oss << "applied " << edits.size() << (edits.size() == 1 ? " edit" : " edits") << " to '" << path << "'";
    return toolSuccess(oss.str());
}

ToolOutcome executeBash(const Json& args) {
    std::string error;
    std::string command;
    if (!getStringArg(args, "command", true, "", command, error)) return protocolError(error);
    bool hasTimeout = false;
    double timeout = 60.0;
    if (!getNumberArg(args, "timeout", false, 60.0, hasTimeout, timeout, error)) {
        return protocolError(error);
    }
    if (std::isnan(timeout) || timeout <= 0.0) {
        return toolFailure("bash timeout must be a positive number");
    }
    if (timeout > 86400.0) timeout = 86400.0;

    BashResult result = runBash(command, timeout);
    if (result.spawnError) return toolFailure(result.error);

    std::ostringstream oss;
    oss << "exit code: " << result.exitCode << "\n";
    oss << "timed out: " << (result.timedOut ? "true" : "false") << "\n";
    oss << "stdout:\n" << result.out;
    if (!result.out.empty() && result.out.back() != '\n') oss << "\n";
    oss << "stderr:\n" << result.err;
    if (!result.err.empty() && result.err.back() != '\n') oss << "\n";
    ToolOutcome outcome = toolSuccess(oss.str());
    if (result.timedOut || result.exitCode != 0) outcome.isError = true;
    return outcome;
}

} // namespace

ToolRegistry::ToolRegistry(const Config& config) : alias_(config.alias) {
    auto add = [&](const std::string& bare, const std::string& description, Json schema) {
        ToolDef def;
        def.bare = bare;
        def.name = alias_.empty() ? bare : alias_ + "-" + bare;
        def.description = description;
        def.inputSchema = std::move(schema);
        defs_.push_back(std::move(def));
    };

    add("hello", "Greet a name.", buildHelloSchema());
    add("echo", "Return the message unchanged.", buildEchoSchema());
    add("utc_now", "Report the current UTC time and epoch milliseconds.", buildEmptySchema());
    add("whoami", "Describe root, confinement, peer, transport and session.", buildEmptySchema());
    if (config.fileTools) {
        add("read", "Read file bytes selected by line.", buildReadSchema());
        add("write", "Write file content atomically or append.", buildWriteSchema());
        add("edit", "Apply all-or-nothing text edits to a file.", buildEditSchema());
    }
    if (config.bash) {
        add("bash", "Run a command through the platform shell.", buildBashSchema());
    }
}

std::vector<std::string> ToolRegistry::names() const {
    std::vector<std::string> out;
    for (const ToolDef& def : defs_) out.push_back(def.name);
    return out;
}

bool ToolRegistry::isPublished(const std::string& name) const {
    for (const ToolDef& def : defs_) {
        if (def.name == name) return true;
    }
    return false;
}

std::string ToolRegistry::bareName(const std::string& published) const {
    for (const ToolDef& def : defs_) {
        if (def.name == published) return def.bare;
    }
    return "";
}

std::string ToolRegistry::unknownToolMessage(const std::string& name) const {
    if (alias_.empty()) {
        return "unknown tool '" + name +
               "': this server publishes tools with no prefix (prefix '')";
    }
    return "unknown tool '" + name + "': this server publishes tools with prefix '" + alias_ + "-'";
}

ToolOutcome executeTool(const ToolRegistry& registry, const std::string& publishedName,
                        const Json& arguments, const Config& config,
                        const std::string& peerIp, const std::string& sessionId) {
    std::string bare = registry.bareName(publishedName);
    if (bare == "hello") {
        std::string error;
        std::string name;
        bool loud = false;
        if (!getStringArg(arguments, "name", false, "world", name, error)) return protocolError(error);
        if (!getBoolArg(arguments, "loud", false, loud, error)) return protocolError(error);
        std::string text = "Hello, " + name + "!";
        if (loud) {
            for (char& c : text) {
                if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
            }
        }
        return toolSuccess(text);
    }
    if (bare == "echo") {
        std::string error;
        std::string message;
        if (!getStringArg(arguments, "message", true, "", message, error)) return protocolError(error);
        return toolSuccess(message);
    }
    if (bare == "utc_now") {
        auto now = std::chrono::system_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        std::ostringstream oss;
        oss << iso8601Utc(now) << " (epoch_ms=" << ms << " millis)";
        return toolSuccess(oss.str());
    }
    if (bare == "whoami") {
        std::ostringstream oss;
        oss << "root: " << config.rootDisplay << "\n";
        oss << "confinement: " << (config.allowOutsideRoot ? "off (disabled)" : "on (enabled)") << "\n";
        oss << "peer: " << peerIp << "\n";
        oss << "transport: streamable-http\n";
        oss << "session: " << (sessionId.empty() ? "none" : sessionId);
        return toolSuccess(oss.str());
    }
    if (bare == "read") return executeRead(arguments, config);
    if (bare == "write") return executeWrite(arguments, config);
    if (bare == "edit") return executeEdit(arguments, config);
    if (bare == "bash") return executeBash(arguments);
    return protocolError("unknown tool '" + publishedName + "'");
}

} // namespace ggmcp
