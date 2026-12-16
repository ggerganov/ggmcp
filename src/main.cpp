#include "config.h"
#include "server.h"
#include "tools.h"

#include <csignal>
#include <iostream>
#include <thread>

#ifdef _WIN32
#include <windows.h>
static HANDLE g_shutdown_event = nullptr;
static BOOL WINAPI console_handler(DWORD type) {
  switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      if (g_shutdown_event) SetEvent(g_shutdown_event);
      return TRUE;
    default:
      return FALSE;
  }
}
#endif

int main(int argc, char **argv) {
  ParseResult pr = parse_args(argc, argv);
  if (pr.exited) return pr.exit_code;
  if (!pr.ok) return 2;

  Config cfg = pr.config;
  std::vector<Tool> tools = build_tools(cfg);
  McpServer server(cfg, tools);
  if (!server.bind()) {
    std::cerr << "ggmcp: cannot bind to " << cfg.host << ":" << cfg.port << "\n";
    return 2;
  }

#ifdef _WIN32
  g_shutdown_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (g_shutdown_event) {
    SetConsoleCtrlHandler(console_handler, TRUE);
  }
#else
  std::signal(SIGPIPE, SIG_IGN);
  sigset_t shutdown_set;
  sigemptyset(&shutdown_set);
  sigaddset(&shutdown_set, SIGINT);
  sigaddset(&shutdown_set, SIGTERM);
  sigprocmask(SIG_BLOCK, &shutdown_set, nullptr);
#endif

  std::thread server_thread([&server]() { server.listen(); });
  server.wait_until_ready();
  if (!cfg.quiet) server.print_startup();

#ifdef _WIN32
  if (g_shutdown_event) {
    WaitForSingleObject(g_shutdown_event, INFINITE);
  } else {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(60));
    }
  }
  server.stop();
  server_thread.join();
  if (g_shutdown_event) CloseHandle(g_shutdown_event);
#else
  int sig = 0;
  sigwait(&shutdown_set, &sig);
  server.stop();
  server_thread.join();
#endif
  return 0;
}
