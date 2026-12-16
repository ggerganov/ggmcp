#pragma once

#include <exception>
#include <string>

struct RpcError : public std::exception {
  int code;
  std::string message;
  RpcError(int c, std::string m) : code(c), message(std::move(m)) {}
  const char *what() const noexcept override { return message.c_str(); }
};
