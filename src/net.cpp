#include "net.hpp"

#include <cerrno>
#include <cstring>
#include <thread>

#ifndef _WIN32
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace ggmcp {

namespace {

std::string lastSocketError() {
#ifdef _WIN32
    int code = WSAGetLastError();
    char* buffer = nullptr;
    DWORD length = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                      FORMAT_MESSAGE_IGNORE_INSERTS,
                                  nullptr, static_cast<DWORD>(code), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                  reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    std::string message;
    if (length && buffer) {
        message.assign(buffer, length);
        LocalFree(buffer);
        while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
    } else {
        message = "error " + std::to_string(code);
    }
    return message;
#else
    return std::strerror(errno);
#endif
}

} // namespace

bool initSockets() {
#ifdef _WIN32
    WSADATA data{};
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
#else
    return true;
#endif
}

void cleanupSockets() {
#ifdef _WIN32
    WSACleanup();
#endif
}

void closeSocket(Socket socket) {
#ifdef _WIN32
    closesocket(socket);
#else
    ::close(socket);
#endif
}

int recvSome(Socket socket, void* buffer, size_t length) {
    for (;;) {
#ifdef _WIN32
        int n = ::recv(socket, static_cast<char*>(buffer), static_cast<int>(length), 0);
        if (n < 0 && WSAGetLastError() == WSAEINTR) continue;
#else
        ssize_t n = ::recv(socket, buffer, length, 0);
        if (n < 0 && errno == EINTR) continue;
#endif
        return static_cast<int>(n);
    }
}

bool sendAll(Socket socket, const char* data, size_t length) {
    size_t offset = 0;
    while (offset < length) {
#ifdef _WIN32
        int n = ::send(socket, data + offset, static_cast<int>(length - offset), 0);
        if (n < 0) {
            if (WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
#else
        ssize_t n = ::send(socket, data + offset, length - offset, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
#endif
        if (n <= 0) return false;
        offset += static_cast<size_t>(n);
    }
    return true;
}

std::string peerAddress(Socket socket) {
    struct sockaddr_storage address{};
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getpeername(socket, reinterpret_cast<struct sockaddr*>(&address), &length) != 0) {
        return "unknown";
    }
    char host[1024];
    if (getnameinfo(reinterpret_cast<struct sockaddr*>(&address), length,
                    host, sizeof(host), nullptr, 0, NI_NUMERICHOST) != 0) {
        return "unknown";
    }
    return std::string(host);
}

Socket createListener(const std::string& host, int port, std::string& error) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo* results = nullptr;
    std::string portText = std::to_string(port);
    int rc = getaddrinfo(host.empty() ? nullptr : host.c_str(), portText.c_str(), &hints, &results);
    if (rc != 0) {
        error = "cannot resolve host '" + host + "': " + gai_strerror(rc);
        return kInvalidSocket;
    }
    std::string lastError = "cannot bind " + host + ":" + portText;
    for (struct addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
#ifdef _WIN32
        Socket sock = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == INVALID_SOCKET) {
            lastError = "cannot bind " + host + ":" + portText + ": " + lastSocketError();
            continue;
        }
#ifdef SO_EXCLUSIVEADDRUSE
        int exclusive = 1;
        setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#endif
#else
        int sock = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) {
            lastError = "cannot bind " + host + ":" + portText + ": " + lastSocketError();
            continue;
        }
        int reuse = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
        if (::bind(sock, ai->ai_addr, ai->ai_addrlen) != 0) {
            lastError = "cannot bind " + host + ":" + portText + ": " + lastSocketError();
            closeSocket(sock);
            continue;
        }
        if (::listen(sock, SOMAXCONN) != 0) {
            lastError = "cannot listen on " + host + ":" + portText + ": " + lastSocketError();
            closeSocket(sock);
            continue;
        }
        freeaddrinfo(results);
        return sock;
    }
    freeaddrinfo(results);
    error = lastError;
    return kInvalidSocket;
}

void acceptLoop(Socket listener, const std::function<void(Socket, const std::string&)>& handler,
                const std::function<bool()>& shouldStop) {
    while (!shouldStop()) {
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = listener;
        pfd.events = POLLRDNORM;
        int pr = WSAPoll(&pfd, 1, 200);
        if (pr == 0) continue;
        if (pr < 0) {
            if (shouldStop()) break;
            continue;
        }
        if (!(pfd.revents & (POLLRDNORM | POLLIN))) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                if (shouldStop()) break;
            }
            continue;
        }
        struct sockaddr_storage address{};
        int length = sizeof(address);
        Socket client = ::accept(listener, reinterpret_cast<struct sockaddr*>(&address), &length);
        if (client == INVALID_SOCKET) continue;
#else
        struct pollfd pfd{};
        pfd.fd = listener;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, 200);
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (shouldStop()) break;
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            if (shouldStop()) break;
            continue;
        }
        Socket client = ::accept(listener, nullptr, nullptr);
        if (client < 0) continue;
#endif
        std::string peer = peerAddress(client);
        std::thread([handler, client, peer]() { handler(client, peer); }).detach();
    }
}

} // namespace ggmcp
