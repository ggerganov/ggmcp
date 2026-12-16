#pragma once

#include <string>

struct CommandResult {
  std::string out;
  std::string err;
  int exit_code = 0;
  bool timed_out = false;
  bool spawn_error = false;
  std::string spawn_message;
};

CommandResult run_command(const std::string &command, long long timeout_ms);
