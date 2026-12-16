#include "ggmcp/stdio.hpp"

#ifndef _WIN32
#include <poll.h>
#include <string.h>
#include <unistd.h>
#else
#include <windows.h>

#include <io.h>
#include <mutex>
#include <thread>
#endif

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>

#include "ggmcp/config.hpp"
#include "ggmcp/json.hpp"
#include "ggmcp/protocol.hpp"

namespace ggmcp {
namespace {

// One response per line, flushed on its own: a client reads the stream line by
// line and must see each answer as soon as it is written.
bool write_line(int fd, const std::string& text) {
    std::string body = text;
    body += '\n';
    std::size_t left = body.size();
    const char* at = body.data();
    while (left > 0) {
#ifndef _WIN32
        const ssize_t written = ::write(fd, at, left);
#else
        const int written = ::_write(fd, at, static_cast<unsigned int>(left));
#endif
        if (written > 0) {
            at += written;
            left -= static_cast<std::size_t>(written);
            continue;
        }
#ifndef _WIN32
        if (written < 0 && errno == EINTR) continue;
#else
        if (written < 0 && errno == EINTR) continue;
#endif
        return false;
    }
    return true;
}

#ifdef _WIN32
// The Windows shape of the loop above: no poll() over a console or pipe, so a
// reader thread blocks on ReadFile and posts the bytes into a queue; the loop
// waits on that queue's event and the core's stop event instead.
int run_stdio_windows(const Config& config, Core& core) {
    (void)config;

    HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
    if (input == nullptr || input == INVALID_HANDLE_VALUE) return 0;

    HANDLE wakeup = static_cast<HANDLE>(core.wakeup_event());
    HANDLE data = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);  // auto-reset
    if (data == nullptr) return 0;

    std::mutex mu;
    std::string pending;  // bytes read but not yet closed by a newline
    std::atomic<bool> eof{false};

    std::thread reader([&mu, &pending, &eof, input, data]() {
        char chunk[8192];
        for (;;) {
            DWORD got = 0;
            const BOOL ok = ::ReadFile(input, chunk, sizeof(chunk), &got, nullptr);
            if (!ok || got == 0) {  // stdin closed, or the terminal went away
                eof.store(true);
                ::SetEvent(data);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                pending.append(chunk, got);
            }
            ::SetEvent(data);
        }
    });

    for (;;) {
        HANDLE watched[2] = {data, wakeup != nullptr ? wakeup : data};
        const DWORD waited = ::WaitForMultipleObjects(2, watched, FALSE, INFINITE);
        if (waited == WAIT_FAILED) break;
        if (core.stopping()) break;

        // Take everything queued so far, then answer the complete lines.
        std::string lines;
        {
            std::lock_guard<std::mutex> lock(mu);
            lines.swap(pending);
        }

        std::size_t edge = 0;
        while ((edge = lines.find('\n')) != std::string::npos) {
            const std::string line = lines.substr(0, edge);
            lines.erase(0, edge + 1);
            if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;

            RequestEnvelope env;
            env.transport = "stdio";
            env.address = "stdio";

            const Outcome outcome = core.handle_body(line, env);
            if (!outcome.has_body) continue;  // a notification is answered with nothing
            if (!write_line(_fileno(stdout), dump_safely(outcome.body))) break;
        }
        // Whatever is left belongs to the next wakeup; put it back.
        {
            std::lock_guard<std::mutex> lock(mu);
            pending.insert(pending.begin(), lines.begin(), lines.end());
        }

        if (eof.load()) {
            // Drain once more so a final line without a newline still gets answered?
            // No: the POSIX loop drops it too (it waits for '\n'). Stop here.
            break;
        }
    }

    // The reader may still be blocked in ReadFile. On the stop path the process
    // is on its way out; detach rather than cancel console input, which cannot
    // be cancelled portably.
    reader.detach();
    ::CloseHandle(data);
    return 0;
}
#endif  // _WIN32

}  // namespace

#ifndef _WIN32
int run_stdio(const Config& config, Core& core) {
    (void)config;

    std::string pending;  // bytes read but not yet closed by a newline
    char chunk[8192];

    for (;;) {
        struct pollfd watched[2];
        nfds_t count = 0;
        watched[count++] = {STDIN_FILENO, POLLIN, 0};
        const int wakeup = core.wakeup();
        if (wakeup >= 0) watched[count++] = {wakeup, POLLIN, 0};

        const int ready = ::poll(watched, count, -1);
        if (core.stopping()) return 0;
        if (ready < 0) {
            if (errno == EINTR) continue;
            return 0;
        }

        if ((watched[0].revents & POLLIN) == 0) {
            if ((watched[0].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) return 0;
            continue;
        }

        const ssize_t got = ::read(STDIN_FILENO, chunk, sizeof(chunk));
        if (got <= 0) return 0;  // stdin closed, or the terminal went away
        pending.append(chunk, static_cast<std::size_t>(got));

        std::size_t edge = 0;
        while ((edge = pending.find('\n')) != std::string::npos) {
            const std::string line = pending.substr(0, edge);
            pending.erase(0, edge + 1);
            if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;

            RequestEnvelope env;
            env.transport = "stdio";
            env.address = "stdio";

            const Outcome outcome = core.handle_body(line, env);
            if (!outcome.has_body) continue;  // a notification is answered with nothing
            if (!write_line(STDOUT_FILENO, dump_safely(outcome.body))) return 0;
        }
    }
}
#else
int run_stdio(const Config& config, Core& core) { return run_stdio_windows(config, core); }
#endif

}  // namespace ggmcp