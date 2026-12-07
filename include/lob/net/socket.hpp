#pragma once

// Minimal portable TCP socket layer (Winsock on Windows, BSD sockets
// elsewhere): just what the gateway and client need.

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lob::net {

#if defined(_WIN32)
using socket_t = SOCKET;
using pollfd_t = WSAPOLLFD;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
using pollfd_t = ::pollfd;
inline constexpr socket_t kInvalidSocket = -1;
#endif

// Winsock must be initialised once per process. Construct one of these
// (e.g. as a static) before any socket call. No-op on POSIX.
class NetInit {
public:
    NetInit() {
#if defined(_WIN32)
        WSADATA d;
        ok_ = WSAStartup(MAKEWORD(2, 2), &d) == 0;
#endif
    }
    ~NetInit() {
#if defined(_WIN32)
        if (ok_) WSACleanup();
#endif
    }
    NetInit(const NetInit&) = delete;
    NetInit& operator=(const NetInit&) = delete;
    bool ok() const noexcept { return ok_; }

private:
    bool ok_ = true;
};

inline void close_socket(socket_t s) noexcept {
    if (s == kInvalidSocket) return;
#if defined(_WIN32)
    closesocket(s);
#else
    ::close(s);
#endif
}

inline bool set_nonblocking(socket_t s) noexcept {
#if defined(_WIN32)
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

// Disable Nagle's algorithm. With Nagle on, a small message can sit in the
// kernel for up to ~40-200 ms waiting to be coalesced (worse when combined
// with delayed ACKs). Every low-latency TCP protocol turns it off.
inline bool set_nodelay(socket_t s) noexcept {
    int on = 1;
    return setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof on) == 0;
}

inline bool would_block() noexcept {
#if defined(_WIN32)
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

// Returns bytes received, 0 on orderly close, -1 on error, -2 if it would block.
inline long recv_some(socket_t s, char* buf, std::size_t len) noexcept {
#if defined(_WIN32)
    const int n = ::recv(s, buf, static_cast<int>(len), 0);
#else
    const ssize_t n = ::recv(s, buf, len, 0);
#endif
    if (n >= 0) return static_cast<long>(n);
    return would_block() ? -2 : -1;
}

// Returns bytes sent (possibly fewer than len), -1 on error, -2 if it would block.
inline long send_some(socket_t s, const char* buf, std::size_t len) noexcept {
#if defined(_WIN32)
    const int n = ::send(s, buf, static_cast<int>(len), 0);
#else
    const ssize_t n = ::send(s, buf, len, MSG_NOSIGNAL);
#endif
    if (n >= 0) return static_cast<long>(n);
    return would_block() ? -2 : -1;
}

inline int poll_sockets(pollfd_t* fds, std::size_t n, int timeout_ms) noexcept {
#if defined(_WIN32)
    return WSAPoll(fds, static_cast<ULONG>(n), timeout_ms);
#else
    return ::poll(fds, static_cast<nfds_t>(n), timeout_ms);
#endif
}

// Listening socket on host:port (port 0 = OS picks a free one). Non-blocking.
inline socket_t listen_tcp(const char* host, std::uint16_t port, int backlog = 64) noexcept {
    socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) return kInvalidSocket;
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof on);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        ::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(s, backlog) != 0 ||
        !set_nonblocking(s)) {
        close_socket(s);
        return kInvalidSocket;
    }
    return s;
}

inline std::uint16_t local_port(socket_t s) noexcept {
    sockaddr_in addr{};
#if defined(_WIN32)
    int len = sizeof addr;
#else
    socklen_t len = sizeof addr;
#endif
    if (getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
    return ntohs(addr.sin_port);
}

// Blocking connect with TCP_NODELAY set.
inline socket_t connect_tcp(const char* host, std::uint16_t port) noexcept {
    socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidSocket) return kInvalidSocket;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        close_socket(s);
        return kInvalidSocket;
    }
    set_nodelay(s);
    return s;
}

}  // namespace lob::net
