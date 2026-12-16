#include "shell.h"

#include <chrono>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef _WIN32
static std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
  return out;
}

static void read_pipe_all(HANDLE pipe, std::string *out) {
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(pipe, buf, sizeof(buf), &n, nullptr) && n > 0) {
    out->append(buf, n);
  }
}
#endif

CommandResult run_command(const std::string &command, long long timeout_ms) {
  CommandResult res;
  if (timeout_ms < 0) timeout_ms = 0;

#ifdef _WIN32
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&out_r, &out_w, &sa, 0) || !CreatePipe(&err_r, &err_w, &sa, 0)) {
    res.spawn_error = true;
    res.spawn_message = "cannot create pipes";
    return res;
  }
  SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

  HANDLE in_h = GetStdHandle(STD_INPUT_HANDLE);
  bool close_in = false;
  if (in_h == nullptr || in_h == INVALID_HANDLE_VALUE) {
    in_h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, 0, nullptr);
    if (in_h == INVALID_HANDLE_VALUE) {
      in_h = nullptr;
    } else {
      close_in = true;
    }
  }

  std::wstring wcmd = L"cmd.exe /c " + utf8_to_wide(command);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = out_w;
  si.hStdError = err_w;
  si.hStdInput = in_h;

  PROCESS_INFORMATION pi{};
  std::wstring mutable_cmd = wcmd;
  BOOL ok = CreateProcessW(nullptr, &mutable_cmd[0], nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP, nullptr,
                           nullptr, &si, &pi);
  CloseHandle(out_w);
  CloseHandle(err_w);
  if (close_in && in_h) CloseHandle(in_h);
  if (!ok) {
    CloseHandle(out_r);
    CloseHandle(err_r);
    res.spawn_error = true;
    res.spawn_message = "cannot start cmd.exe";
    return res;
  }

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
    AssignProcessToJobObject(job, pi.hProcess);
  }

  std::thread t_out(read_pipe_all, out_r, &res.out);
  std::thread t_err(read_pipe_all, err_r, &res.err);

  DWORD wait = WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeout_ms));
  if (wait == WAIT_TIMEOUT) {
    res.timed_out = true;
    if (job) TerminateJobObject(job, 1);
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
  }

  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  if (res.timed_out) {
    res.exit_code = 124;
  } else {
    res.exit_code = static_cast<int>(code);
  }

  t_out.join();
  t_err.join();

  CloseHandle(out_r);
  CloseHandle(err_r);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (job) CloseHandle(job);
  return res;
#else
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
    if (out_pipe[0] >= 0) {
      close(out_pipe[0]);
      close(out_pipe[1]);
    }
    res.spawn_error = true;
    res.spawn_message = "cannot create pipes";
    return res;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    res.spawn_error = true;
    res.spawn_message = "cannot fork";
    return res;
  }

  if (pid == 0) {
    setsid();
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char *>(nullptr));
    _exit(127);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);

  auto set_nonblock = [](int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  };
  set_nonblock(out_pipe[0]);
  set_nonblock(err_pipe[0]);

  bool out_open = true;
  bool err_open = true;
  bool child_exited = false;
  int status = 0;
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(timeout_ms);
  auto drain_deadline = std::chrono::steady_clock::time_point::max();

  auto drain_fd = [](int fd, std::string &dst, bool &open) {
    char buf[8192];
    for (;;) {
      ssize_t n = read(fd, buf, sizeof(buf));
      if (n > 0) {
        dst.append(buf, static_cast<size_t>(n));
      } else if (n == 0) {
        close(fd);
        open = false;
        return;
      } else if (errno == EINTR) {
        continue;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      } else {
        close(fd);
        open = false;
        return;
      }
    }
  };

  while (out_open || err_open) {
    auto now = std::chrono::steady_clock::now();
    auto limit = deadline;
    if (child_exited && drain_deadline < limit) limit = drain_deadline;
    if (now >= limit) {
      if (!child_exited || now >= deadline) res.timed_out = true;
      break;
    }
    struct pollfd fds[2];
    int nfds = 0;
    int out_idx = -1, err_idx = -1;
    if (out_open) {
      out_idx = nfds;
      fds[nfds].fd = out_pipe[0];
      fds[nfds].events = POLLIN;
      fds[nfds].revents = 0;
      nfds++;
    }
    if (err_open) {
      err_idx = nfds;
      fds[nfds].fd = err_pipe[0];
      fds[nfds].events = POLLIN;
      fds[nfds].revents = 0;
      nfds++;
    }
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(limit - now).count();
    int timeout = remaining > 50 ? 50 : static_cast<int>(remaining < 0 ? 0 : remaining);
    int pr = poll(fds, nfds, timeout);
    if (pr > 0) {
      if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        drain_fd(out_pipe[0], res.out, out_open);
      }
      if (err_idx >= 0 && (fds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
        drain_fd(err_pipe[0], res.err, err_open);
      }
    }
    if (!child_exited) {
      pid_t r = waitpid(pid, &status, WNOHANG);
      if (r == pid) {
        child_exited = true;
        drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
      }
    }
  }

  if (res.timed_out) {
    kill(-pid, SIGTERM);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    kill(-pid, SIGKILL);
    if (!child_exited) {
      waitpid(pid, &status, 0);
      child_exited = true;
    }
  } else if (!child_exited) {
    waitpid(pid, &status, 0);
    child_exited = true;
  }

  if (out_open) close(out_pipe[0]);
  if (err_open) close(err_pipe[0]);

  if (res.timed_out) {
    res.exit_code = 124;
  } else if (WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.exit_code = 128 + WTERMSIG(status);
  } else {
    res.exit_code = 1;
  }
  return res;
#endif
}
