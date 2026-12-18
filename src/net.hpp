#pragma once

#include <cstddef>
#include <functional>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kInvalidSocket = -1;
#endif

namespace ggmcp {

bool initSockets();
void cleanupSockets();
Socket createListener(const std::string& host, int port, std::string& error);
void closeSocket(Socket socket);
int recvSome(Socket socket, void* buffer, size_t length);
bool sendAll(Socket socket, const char* data, size_t length);
std::string peerAddress(Socket socket);
void acceptLoop(Socket listener, const std::function<void(Socket, const std::string&)>& handler,
                const std::function<bool()>& shouldStop);

} // namespace ggmcp
