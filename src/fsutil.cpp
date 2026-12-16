#include "fsutil.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

#ifdef _WIN32
static std::wstring to_wide(const std::string &s);
#endif

static std::string lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

bool path_is_within(const fs::path &root, const fs::path &p) {
  fs::path r = root.lexically_normal();
  fs::path q = p.lexically_normal();
  auto ri = r.begin();
  auto qi = q.begin();
  for (; ri != r.end(); ++ri, ++qi) {
    if (qi == q.end()) return false;
    std::string rc = ri->string();
    std::string qc = qi->string();
#ifdef _WIN32
    rc = lower_ascii(rc);
    qc = lower_ascii(qc);
#endif
    if (rc != qc) return false;
  }
  return true;
}

bool resolve_confined_path(const std::string &root, bool allow_outside_root,
                           const std::string &requested, fs::path &out,
                           std::string &err) {
  if (requested.empty()) {
    err = "empty path";
    return false;
  }
  fs::path given(requested);
  if (allow_outside_root) {
    out = given;
    return true;
  }

  fs::path root_path(root);
  fs::path candidate = given.is_absolute() ? given : (root_path / given);
  std::error_code ec;
  fs::path resolved = fs::weakly_canonical(candidate, ec);
  if (ec) {
    err = "cannot resolve path \"" + requested + "\": " + ec.message();
    return false;
  }

  for (int depth = 0; depth < 40; ++depth) {
    std::error_code sec;
    auto st = fs::symlink_status(resolved, sec);
    if (sec || !fs::is_symlink(st)) break;
    fs::path target = fs::read_symlink(resolved, sec);
    if (sec) {
      err = "cannot resolve path \"" + requested + "\": " + sec.message();
      return false;
    }
    fs::path next = target.is_absolute() ? target : (resolved.parent_path() / target);
    fs::path next_resolved = fs::weakly_canonical(next, sec);
    if (sec) {
      err = "cannot resolve path \"" + requested + "\": " + sec.message();
      return false;
    }
    resolved = next_resolved;
  }

  if (!path_is_within(root_path, resolved)) {
    err = "path \"" + requested + "\" is outside the root";
    return false;
  }
  out = resolved;
  return true;
}

bool ensure_parent_dirs(const fs::path &parent,
                        std::vector<fs::path> &created, std::string &err) {
  if (parent.empty()) return true;
  std::error_code ec;
  if (fs::is_directory(parent, ec)) return true;

  fs::path cur;
  for (auto it = parent.begin(); it != parent.end(); ++it) {
    cur /= *it;
    if (cur.empty()) continue;
    std::error_code sec;
    auto st = fs::status(cur, sec);
    if (!sec && fs::exists(st)) {
      if (!fs::is_directory(st)) {
        err = "\"" + cur.string() + "\" is not a directory";
        return false;
      }
      continue;
    }
    if (sec && sec != std::errc::no_such_file_or_directory) {
      err = sec.message();
      return false;
    }
    std::error_code cec;
    bool ok = fs::create_directory(cur, cec);
    if (cec) {
      err = cec.message();
      return false;
    }
    if (ok) {
      created.push_back(cur);
    } else {
      std::error_code cec2;
      if (!fs::is_directory(cur, cec2)) {
        err = "cannot create directory \"" + cur.string() + "\"";
        return false;
      }
    }
  }
  return true;
}

void remove_created_dirs(std::vector<fs::path> &created) {
  for (auto it = created.rbegin(); it != created.rend(); ++it) {
    std::error_code ec;
    fs::remove(*it, ec);
  }
  created.clear();
}

bool read_file_bytes(const fs::path &path, std::string &out, std::string &err) {
  std::error_code ec;
  auto st = fs::status(path, ec);
  if (ec) {
    err = ec.message();
    return false;
  }
  if (fs::is_directory(st)) {
    err = "is a directory";
    return false;
  }
  FILE *f = nullptr;
#ifdef _WIN32
  std::wstring wp = to_wide(path.string());
  f = _wfopen(wp.c_str(), L"rb");
#else
  f = std::fopen(path.string().c_str(), "rb");
#endif
  if (!f) {
    err = std::strerror(errno);
    return false;
  }
  out.clear();
  char buf[8192];
  for (;;) {
    size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n > 0) out.append(buf, n);
    if (n < sizeof(buf)) {
      if (std::ferror(f)) {
        err = "read error";
        std::fclose(f);
        return false;
      }
      break;
    }
  }
  std::fclose(f);
  return true;
}

static std::string random_suffix() {
  std::random_device rd;
  std::mt19937_64 gen(rd() ^ static_cast<uint64_t>(
                                std::chrono::steady_clock::now().time_since_epoch().count()));
  uint64_t a = gen();
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%08llx%08llx",
                static_cast<unsigned long long>(a & 0xffffffffULL),
                static_cast<unsigned long long>((a >> 32) & 0xffffffffULL));
  return std::string(buf);
}

#ifndef _WIN32
static bool write_all_posix_fd(int fd, const std::string &content,
                               std::string &err) {
  size_t off = 0;
  while (off < content.size()) {
    ssize_t n = ::write(fd, content.data() + off, content.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      err = std::strerror(errno);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}
#endif

#ifdef _WIN32
static std::wstring to_wide(const std::string &s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                              nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0],
                      n);
  return out;
}

static std::string win_error_message(DWORD code) {
  wchar_t *buf = nullptr;
  DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER |
                               FORMAT_MESSAGE_FROM_SYSTEM |
                               FORMAT_MESSAGE_IGNORE_INSERTS,
                           nullptr, code, 0, reinterpret_cast<wchar_t *>(&buf),
                           0, nullptr);
  std::string out;
  if (n && buf) {
    int wn = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr,
                                 0, nullptr, nullptr);
    if (wn > 0) {
      out.resize(static_cast<size_t>(wn));
      WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), &out[0], wn,
                          nullptr, nullptr);
    }
  }
  if (buf) LocalFree(buf);
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
    out.pop_back();
  }
  if (out.empty()) out = "windows error " + std::to_string(code);
  return out;
}
#endif

bool write_file_atomic(const fs::path &path, const std::string &content,
                       std::string &err) {
  std::error_code ec;
  auto st = fs::status(path, ec);
  if (!ec && fs::is_directory(st)) {
    err = "is a directory";
    return false;
  }
  bool existed = !ec && fs::exists(st);

  fs::path parent = path.parent_path();
  if (parent.empty()) parent = fs::path(".");

  fs::path temp;
  bool opened = false;

#ifdef _WIN32
  HANDLE h = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < 32; ++attempt) {
    temp = parent / (".ggmcp-" + std::to_string(GetCurrentProcessId()) + "-" +
                     random_suffix() + ".tmp");
    std::wstring wt = to_wide(temp.string());
    h = CreateFileW(wt.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      opened = true;
      break;
    }
    if (GetLastError() != ERROR_FILE_EXISTS) {
      err = win_error_message(GetLastError());
      return false;
    }
  }
  if (!opened) {
    err = "cannot create temporary file";
    return false;
  }
  size_t off = 0;
  while (off < content.size()) {
    DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(content.size() - off, 1u << 20));
    DWORD written = 0;
    if (!WriteFile(h, content.data() + off, chunk, &written, nullptr)) {
      err = win_error_message(GetLastError());
      CloseHandle(h);
      DeleteFileW(to_wide(temp.string()).c_str());
      return false;
    }
    off += written;
  }
  CloseHandle(h);
  std::wstring wt = to_wide(temp.string());
  std::wstring wp = to_wide(path.string());
  if (!MoveFileExW(wt.c_str(), wp.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    err = win_error_message(GetLastError());
    DeleteFileW(wt.c_str());
    return false;
  }
  return true;
#else
  int fd = -1;
  for (int attempt = 0; attempt < 32; ++attempt) {
    temp = parent / (".ggmcp-" + std::to_string(static_cast<long long>(getpid())) +
                     "-" + random_suffix() + ".tmp");
    fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd >= 0) {
      opened = true;
      break;
    }
    if (errno != EEXIST) {
      err = std::strerror(errno);
      return false;
    }
  }
  if (!opened) {
    err = "cannot create temporary file";
    return false;
  }
  if (existed) {
    std::error_code pec;
    auto perms = fs::status(path, pec).permissions();
    if (!pec) {
      fs::permissions(temp, perms, pec);
    }
  }
  if (!write_all_posix_fd(fd, content, err)) {
    ::close(fd);
    ::unlink(temp.c_str());
    return false;
  }
  if (::close(fd) != 0) {
    err = std::strerror(errno);
    ::unlink(temp.c_str());
    return false;
  }
  if (::rename(temp.c_str(), path.c_str()) != 0) {
    err = std::strerror(errno);
    ::unlink(temp.c_str());
    return false;
  }
  return true;
#endif
}

bool write_file_append(const fs::path &path, const std::string &content,
                       std::string &err) {
  std::error_code ec;
  auto st = fs::status(path, ec);
  if (!ec && fs::is_directory(st)) {
    err = "is a directory";
    return false;
  }
#ifdef _WIN32
  std::wstring wp = to_wide(path.string());
  HANDLE h = CreateFileW(wp.c_str(), FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    err = win_error_message(GetLastError());
    return false;
  }
  size_t off = 0;
  while (off < content.size()) {
    DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(content.size() - off, 1u << 20));
    DWORD written = 0;
    if (!WriteFile(h, content.data() + off, chunk, &written, nullptr)) {
      err = win_error_message(GetLastError());
      CloseHandle(h);
      return false;
    }
    off += written;
  }
  CloseHandle(h);
  return true;
#else
  int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
  if (fd < 0) {
    err = std::strerror(errno);
    return false;
  }
  bool ok = write_all_posix_fd(fd, content, err);
  if (::close(fd) != 0 && ok) {
    err = std::strerror(errno);
    ok = false;
  }
  return ok;
#endif
}

std::string system_error_message() {
#ifdef _WIN32
  return win_error_message(GetLastError());
#else
  return std::strerror(errno);
#endif
}
