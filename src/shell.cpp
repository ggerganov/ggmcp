#include "ggmcp/shell.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <windows.h>

#include <atomic>
#include <thread>
#include <vector>
#endif

namespace ggmcp {
namespace {

#ifndef _WIN32
void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// Empty the pipe. True means the far end is gone and nothing more will arrive.
bool drain(int fd, std::string& into) {
    for (;;) {
        char buffer[65536];
        const ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n > 0) {
            into.append(buffer, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) return true;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
        return true;
    }
}

void wait_a_bit(int fd, std::string& into, int wait_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (::poll(&pfd, 1, wait_ms) > 0) drain(fd, into);
}

#else  // _WIN32

struct PipePair {
    HANDLE read = nullptr;
    HANDLE write = nullptr;
};

bool make_pipe(PipePair& pair) {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;  // the child needs the write ends
    return ::CreatePipe(&pair.read, &pair.write, &sa, 0) != 0;
}

void close_pair(PipePair& pair) {
    if (pair.read != nullptr) ::CloseHandle(pair.read);
    if (pair.write != nullptr) ::CloseHandle(pair.write);
    pair.read = pair.write = nullptr;
}

// Reads the pipe to its end into `into`, then signals `done`. Runs on its own
// thread: the parent must drain both streams while the child runs, or a full
// pipe buffer deadlocks the child.
void pump_pipe(HANDLE pipe, std::string& into, std::atomic<bool>& done) {
    char buffer[65536];
    DWORD got = 0;
    while (::ReadFile(pipe, buffer, sizeof(buffer), &got, nullptr) && got > 0) {
        into.append(buffer, got);
    }
    done.store(true);
}

std::string win_error(unsigned long code) {
    char* message = nullptr;
    const DWORD length = ::FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPSTR>(&message), 0, nullptr);
    std::string out;
    if (length != 0 && message != nullptr) {
        out.assign(message, length);
        while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) out.pop_back();
    }
    ::LocalFree(message);
    if (out.empty()) out = std::to_string(code);
    return out;
}

#endif  // _WIN32

}  // namespace

#ifndef _WIN32
ShellResult run_shell(const std::string& command, int timeout_seconds) {
    ShellResult result;

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        result.error = std::string("pipe: ") + std::strerror(errno);
        return result;
    }
    if (::pipe(err_pipe) != 0) {
        result.error = std::string("pipe: ") + std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return result;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        result.error = std::string("fork: ") + std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return result;
    }

    if (pid == 0) {
        ::setpgid(0, 0);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        const int null = ::open("/dev/null", O_RDONLY);
        if (null >= 0) {
            ::dup2(null, STDIN_FILENO);
            ::close(null);
        }
        // An ignored signal survives exec; the child is meant to die like any other.
        ::signal(SIGPIPE, SIG_DFL);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGQUIT, SIG_DFL);
        ::signal(SIGTSTP, SIG_DFL);
        ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    ::setpgid(pid, 0);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    set_nonblocking(out_pipe[0]);
    set_nonblocking(err_pipe[0]);
    result.started = true;

    const int budget = timeout_seconds < 1 ? 1 : timeout_seconds;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(budget);

    bool out_open = true;
    bool err_open = true;
    bool timed_out = false;
    while (out_open || err_open) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            timed_out = true;
            break;
        }
        int wait_ms = static_cast<int>(left.count() > 200 ? 200 : left.count());
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd fds[2];
        nfds_t count = 0;
        if (out_open) fds[count++] = {out_pipe[0], POLLIN, 0};
        if (err_open) fds[count++] = {err_pipe[0], POLLIN, 0};

        const int ready = ::poll(fds, count, wait_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (nfds_t i = 0; i < count; ++i) {
            if (fds[i].revents == 0) continue;
            const bool is_out = fds[i].fd == out_pipe[0];
            const bool closed =
                drain(is_out ? out_pipe[0] : err_pipe[0], is_out ? result.out : result.err);
            if (!closed) continue;
            if (is_out) {
                out_open = false;
            } else {
                err_open = false;
            }
        }
    }

    if (timed_out) {
        result.timed_out = true;
        ::kill(-pid, SIGKILL);
        if (out_open) wait_a_bit(out_pipe[0], result.out, 200);
        if (err_open) wait_a_bit(err_pipe[0], result.err, 200);
    }

    ::close(out_pipe[0]);
    ::close(err_pipe[0]);

    int status = 0;
    bool reaped = false;
    for (int spin = 0; spin < 200; ++spin) {
        const pid_t gone = ::waitpid(pid, &status, spin > 0 ? WNOHANG : 0);
        if (gone == pid) {
            reaped = true;
            break;
        }
        if (gone < 0 && errno != EINTR) break;
        if (gone == 0) ::usleep(10 * 1000);
    }

    if (!reaped) {
        result.error = "the command could not be reaped";
        return result;
    }

    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
    }
    return result;
}

#else  // _WIN32

ShellResult run_shell(const std::string& command, int timeout_seconds) {
    ShellResult result;

    PipePair out;
    PipePair err;
    if (!make_pipe(out) || !make_pipe(err)) {
        result.error = "pipe: CreatePipe failed (" + win_error(::GetLastError()) + ")";
        close_pair(out);
        close_pair(err);
        return result;
    }
    // The child must not inherit the read ends, or the pumps never see EOF.
    ::SetHandleInformation(out.read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err.read, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  0, nullptr);

    STARTUPINFOW startup;
    std::memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul_in != nullptr && nul_in != INVALID_HANDLE_VALUE
                           ? nul_in
                           : nullptr;
    startup.hStdOutput = out.write;
    startup.hStdError = err.write;

    // The POSIX side runs `/bin/sh -c <command>`; the Windows analogue is the
    // command interpreter. A command holding its own quotes keeps them: cmd
    // takes the rest of the line as-is.
    const std::string line = "cmd.exe /c " + command;
    std::wstring wide(line.begin(), line.end());  // the source strings are ASCII-safe here
    std::vector<wchar_t> argv(wide.begin(), wide.end());
    argv.push_back(L'\0');

    PROCESS_INFORMATION info;
    std::memset(&info, 0, sizeof(info));
    const BOOL created = ::CreateProcessW(
        nullptr, argv.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
        &startup, &info);
    if (nul_in != nullptr && nul_in != INVALID_HANDLE_VALUE) ::CloseHandle(nul_in);

    if (!created) {
        result.error = "cmd.exe: CreateProcess failed (" + win_error(::GetLastError()) + ")";
        close_pair(out);
        close_pair(err);
        return result;
    }
    result.started = true;

    // The parent keeps only the read ends; the child's copies of the write
    // ends die with it, and then the pumps see EOF.
    ::CloseHandle(out.write);
    ::CloseHandle(err.write);
    out.write = err.write = nullptr;

    std::atomic<bool> out_done{false};
    std::atomic<bool> err_done{false};
    std::thread out_pump(pump_pipe, out.read, std::ref(result.out), std::ref(out_done));
    std::thread err_pump(pump_pipe, err.read, std::ref(result.err), std::ref(err_done));

    const int budget = timeout_seconds < 1 ? 1 : timeout_seconds;
    const DWORD wait_ms = static_cast<DWORD>(static_cast<long long>(budget) * 1000);

    if (::WaitForSingleObject(info.hProcess, wait_ms) == WAIT_TIMEOUT) {
        result.timed_out = true;
        // The POSIX side kills the whole process group; here the direct child
        // goes, and anything it left behind loses its stdout handle only if it
        // inherited it — a known, accepted limitation of this port.
        ::TerminateProcess(info.hProcess, 127);
    }
    ::WaitForSingleObject(info.hProcess, INFINITE);

    DWORD code = 0;
    if (::GetExitCodeProcess(info.hProcess, &code)) {
        result.exit_code = static_cast<int>(code);
    }
    ::CloseHandle(info.hProcess);
    ::CloseHandle(info.hThread);

    // Let the pumps finish; a stray grandchild holding a write end must not
    // wedge the tool call, so give them a short grace period and detach.
    const auto grace = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    auto join_or_detach = [&](std::thread& t, const std::atomic<bool>& done) {
        while (!done.load() && std::chrono::steady_clock::now() < grace) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (done.load()) {
            t.join();
        } else {
            t.detach();
        }
    };
    join_or_detach(out_pump, out_done);
    join_or_detach(err_pump, err_done);

    close_pair(out);
    close_pair(err);
    return result;
}

#endif  // _WIN32

}  // namespace ggmcp