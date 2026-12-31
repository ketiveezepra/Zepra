// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The sockets of zepra/os/net.h over BSD sockets (Linux, macOS) and Winsock
// (Windows). Not a translation unit of its own: os_posix.cpp includes it, and
// os_common.cpp does on the systems that build no os_*.cpp yet (Windows and
// macOS today, under ZEPRA_OS_GENERIC_FILES). NeolyxOS has its own in
// os_neolyx.cpp. Include it at file scope, after any namespace is closed.
//
// A socket's value fits an int on every system: NXNet's SSLContext takes the
// descriptor as one. Windows hands out small handle values; a handle that
// would not fit is refused when the socket is made.

#include "zepra/os/net.h"
#include "zepra/os/os.h"

#if ZEPRA_OS_WINDOWS
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <signal.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <unistd.h>
#endif

#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>

namespace zepra::os {

namespace {

constexpr int kWaitInterrupted = -2;   // waitFor() only: a signal handler ran

#if ZEPRA_OS_WINDOWS

using NativeSocket = SOCKET;
using OptionValue = const char*;

// Winsock counts in int
constexpr size_t kMaxTransfer = size_t(1) << 30;

/// Winsock needs starting once in a process; the browser's main() does it
/// too, and a second start only counts up
void startSockets() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA data;
        (void)WSAStartup(MAKEWORD(2, 2), &data);
    });
}

NativeSocket native(Socket s) { return static_cast<NativeSocket>(s); }
int lastError() { return WSAGetLastError(); }
bool wasInterrupted(int error) { return error == WSAEINTR; }
bool connectPending(int error) { return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS; }
int timedOutError() { return WSAETIMEDOUT; }
std::string errorText(int error) { return "socket error " + std::to_string(error); }
void closeNative(NativeSocket handle) { ::closesocket(handle); }

void setNonBlocking(NativeSocket handle, bool on) {
    u_long mode = on ? 1 : 0;
    ioctlsocket(handle, FIONBIO, &mode);
}

/// A new TCP socket that child processes do not inherit, or kNoSocket
Socket newTcpSocket(int family) {
    startSockets();
    const SOCKET handle = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (handle == INVALID_SOCKET) return kNoSocket;
    if (handle > static_cast<SOCKET>(0x7FFFFFFF)) {
        ::closesocket(handle);
        return kNoSocket;
    }
    SetHandleInformation(reinterpret_cast<HANDLE>(handle), HANDLE_FLAG_INHERIT, 0);
    return static_cast<Socket>(handle);
}

/// kWait bits for `s` and `wake` (either may be kNoSocket), 0 on timeout,
/// -1 on error. select() and not WSAPoll(): before Windows 10 2004 WSAPoll
/// does not report a connect that failed.
int waitFor(Socket s, bool forWrite, Socket wake, int timeoutMs) {
    if (s < 0 && wake < 0) {
        Sleep(static_cast<DWORD>(timeoutMs < 0 ? 1000 : timeoutMs));
        return 0;
    }
    fd_set readable, writable, failed;
    FD_ZERO(&readable);
    FD_ZERO(&writable);
    FD_ZERO(&failed);
    if (s >= 0) {
        if (forWrite) {
            FD_SET(native(s), &writable);
            FD_SET(native(s), &failed);   // where a connect that failed shows
        } else {
            FD_SET(native(s), &readable);
        }
    }
    if (wake >= 0) FD_SET(native(wake), &readable);
    timeval tv;
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    // The first argument is ignored by Winsock
    const int rc = ::select(0, &readable, &writable, &failed, timeoutMs < 0 ? nullptr : &tv);
    if (rc == SOCKET_ERROR) return wasInterrupted(lastError()) ? kWaitInterrupted : -1;
    int result = 0;
    if (s >= 0) {
        if (forWrite && (FD_ISSET(native(s), &writable) || FD_ISSET(native(s), &failed))) result |= kWaitWritable;
        if (!forWrite && FD_ISSET(native(s), &readable)) result |= kWaitReadable;
    }
    if (wake >= 0 && FD_ISSET(native(wake), &readable)) result |= kWaitWoken;
    return result;
}

/// The wake-up channel: a byte written to `writeEnd` makes `readEnd`
/// readable. Two connected sockets on the loopback interface, as select()
/// takes nothing but sockets. Both ends do not block.
bool openWakeChannel(Socket& readEnd, Socket& writeEnd) {
    startSockets();
    const SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return false;
    SOCKET writer = INVALID_SOCKET;
    SOCKET reader = INVALID_SOCKET;

    // No other process may take the port over while it listens
    int exclusive = 1;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    int length = sizeof(address);
    bool ok = ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0 &&
              ::listen(listener, 1) == 0;
    if (ok) {
        writer = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        // Ends at once: the listener's queue takes the connection before accept()
        ok = writer != INVALID_SOCKET &&
             ::connect(writer, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    }
    sockaddr_in own{};
    if (ok) {
        length = sizeof(own);
        ok = ::getsockname(writer, reinterpret_cast<sockaddr*>(&own), &length) == 0;
    }
    // The connection taken must be the one just made, not another program's
    for (int tries = 0; ok && reader == INVALID_SOCKET && tries < 4; ++tries) {
        sockaddr_in peer{};
        length = sizeof(peer);
        const SOCKET taken = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &length);
        if (taken == INVALID_SOCKET) break;
        if (peer.sin_port == own.sin_port && peer.sin_addr.s_addr == own.sin_addr.s_addr) {
            reader = taken;
        } else {
            ::closesocket(taken);
        }
    }
    ::closesocket(listener);
    const SOCKET largest = static_cast<SOCKET>(0x7FFFFFFF);
    if (reader == INVALID_SOCKET || reader > largest || writer > largest) {
        if (reader != INVALID_SOCKET) ::closesocket(reader);
        if (writer != INVALID_SOCKET) ::closesocket(writer);
        return false;
    }
    for (SOCKET end : {reader, writer}) {
        setNonBlocking(end, true);
        SetHandleInformation(reinterpret_cast<HANDLE>(end), HANDLE_FLAG_INHERIT, 0);
    }
    int on = 1;
    setsockopt(writer, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    readEnd = static_cast<Socket>(reader);
    writeEnd = static_cast<Socket>(writer);
    return true;
}

void writeWakeByte(Socket end) {
    const char byte = 1;
    // A full buffer already wakes the thread
    (void)::send(native(end), &byte, 1, 0);
}

void drainWake(Socket end) {
    char sink[64];
    while (::recv(native(end), sink, sizeof(sink), 0) > 0) {}
}

#else  // BSD sockets

using NativeSocket = int;
using OptionValue = const void*;

void startSockets() {}

NativeSocket native(Socket s) { return static_cast<NativeSocket>(s); }
int lastError() { return errno; }
bool wasInterrupted(int error) { return error == EINTR; }
bool connectPending(int error) { return error == EINPROGRESS; }
int timedOutError() { return ETIMEDOUT; }
std::string errorText(int error) { return std::strerror(error); }
void closeNative(NativeSocket fd) { ::close(fd); }

void setNonBlocking(NativeSocket fd, bool on) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
}

void keepFromChildren(int fd) { ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD, 0) | FD_CLOEXEC); }

/// A new TCP socket that child processes do not inherit, or kNoSocket
Socket newTcpSocket(int family) {
#ifdef SOCK_CLOEXEC
    const int fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return kNoSocket;
#else
    // macOS
    const int fd = ::socket(family, SOCK_STREAM, 0);
    if (fd < 0) return kNoSocket;
    keepFromChildren(fd);
#endif
#ifdef SO_NOSIGPIPE
    // macOS has no MSG_NOSIGNAL: the socket itself is told not to raise SIGPIPE
    int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    return fd;
}

/// kWait bits for `s` and `wake` (either may be kNoSocket, which poll()
/// skips), 0 on timeout, -1 on error
int waitFor(Socket s, bool forWrite, Socket wake, int timeoutMs) {
    pollfd fds[2];
    fds[0].fd = static_cast<int>(s);
    fds[0].events = static_cast<short>(forWrite ? POLLOUT : POLLIN);
    fds[0].revents = 0;
    fds[1].fd = static_cast<int>(wake);
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    const int rc = ::poll(fds, 2, timeoutMs < 0 ? -1 : timeoutMs);
    if (rc < 0) return wasInterrupted(errno) ? kWaitInterrupted : -1;
    int result = 0;
    // Any answer for the socket, an error or a hang-up too: the caller's
    // recv() or tcpConnectEnd() tells which
    if (fds[0].revents != 0) result |= forWrite ? kWaitWritable : kWaitReadable;
    if (fds[1].revents & POLLIN) result |= kWaitWoken;
    return result;
}

/// The wake-up channel: a byte written to `writeEnd` makes `readEnd`
/// readable. A pipe; both ends do not block.
bool openWakeChannel(Socket& readEnd, Socket& writeEnd) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return false;
    for (int fd : fds) {
        setNonBlocking(fd, true);
        keepFromChildren(fd);
    }
    readEnd = fds[0];
    writeEnd = fds[1];
    return true;
}

void writeWakeByte(Socket end) {
    const char byte = 1;
    // A full pipe already wakes the thread
    (void)!::write(static_cast<int>(end), &byte, 1);
}

void drainWake(Socket end) {
    char sink[64];
    while (::read(static_cast<int>(end), sink, sizeof(sink)) > 0) {}
}

#endif

/// The address in text form, with the port, for connect(). False when it is
/// neither IPv4 nor IPv6.
bool socketAddress(const std::string& address, uint16_t port, sockaddr_storage& storage, socklen_t& length,
                   int& family) {
    std::memset(&storage, 0, sizeof(storage));
    if (address.find(':') != std::string::npos) {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&storage);
        if (inet_pton(AF_INET6, address.c_str(), &v6->sin6_addr) != 1) return false;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
        family = AF_INET6;
        length = sizeof(sockaddr_in6);
    } else {
        auto* v4 = reinterpret_cast<sockaddr_in*>(&storage);
        if (inet_pton(AF_INET, address.c_str(), &v4->sin_addr) != 1) return false;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
        family = AF_INET;
        length = sizeof(sockaddr_in);
    }
    return true;
}

/// What a connect() that was pending ended with: 0 when it was made
int pendingConnectError(Socket s) {
    int error = 0;
    socklen_t length = sizeof(error);
    if (::getsockopt(native(s), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0) {
        return lastError();
    }
    return error;
}

} // namespace

Socket tcpConnect(const Ipv4& addr, uint16_t port, int timeoutMs, std::string* error) {
    const Socket s = newTcpSocket(AF_INET);
    if (s < 0) {
        if (error) *error = errorText(lastError());
        return kNoSocket;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    std::memcpy(&sa.sin_addr, addr.b, 4);
    setNonBlocking(native(s), true);
    int failure = 0;
    if (::connect(native(s), reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        failure = lastError();
        if (connectPending(failure)) {
            const int ready = waitFor(s, true, kNoSocket, timeoutMs);
            if (ready > 0) {
                failure = pendingConnectError(s);
            } else if (ready == 0) {
                failure = timedOutError();
            } else {
                failure = lastError();
            }
        }
    }
    if (failure != 0) {
        if (error) *error = errorText(failure);
        closeNative(native(s));
        return kNoSocket;
    }
    setNonBlocking(native(s), false);
    return s;
}

long send(Socket s, const void* data, size_t size) {
#if ZEPRA_OS_WINDOWS
    // A write to a socket the peer closed fails and no more: no SIGPIPE here
    const int n = ::send(native(s), static_cast<const char*>(data),
                         static_cast<int>(size < kMaxTransfer ? size : kMaxTransfer), 0);
    return n < 0 && lastError() == WSAEWOULDBLOCK ? -2 : n;
#else
    for (;;) {
#ifdef MSG_NOSIGNAL
        const ssize_t n = ::send(native(s), data, size, MSG_NOSIGNAL);
#else
        const ssize_t n = ::send(native(s), data, size, 0);   // SO_NOSIGPIPE is set on the socket
#endif
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
    }
#endif
}

long recv(Socket s, void* data, size_t size) {
#if ZEPRA_OS_WINDOWS
    // No MSG_DONTWAIT: look first. A blocking read that ran into SO_RCVTIMEO
    // would leave the socket unusable.
    const int ready = waitFor(s, false, kNoSocket, 0);
    if (ready < 0) return ready == kWaitInterrupted ? -2 : -1;
    if (ready == 0) return -2;
    const int n = ::recv(native(s), static_cast<char*>(data), static_cast<int>(size < kMaxTransfer ? size : kMaxTransfer),
                         0);
    if (n >= 0) return n;
    return lastError() == WSAEWOULDBLOCK ? -2 : -1;
#else
    for (;;) {
        const ssize_t n = ::recv(native(s), data, size, MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
    }
#endif
}

void close(Socket s) {
    if (s >= 0) closeNative(native(s));
}

int waitReadable(Socket s, int timeoutMs) {
    const int ready = waitFor(s, false, kNoSocket, timeoutMs);
    return ready < 0 ? -1 : (ready > 0 ? 1 : 0);
}

bool resolve(const std::string& host, std::vector<Ipv4>& out, int timeoutMs) {
    (void)timeoutMs;  // getaddrinfo has no timeout
    out.clear();
    Ipv4 lit;
    if (parseIpv4(host, lit)) {
        out.push_back(lit);
        return true;
    }
    startSockets();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) return false;
    for (addrinfo* a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET) continue;
        Ipv4 ip;
        std::memcpy(ip.b, &reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr, 4);
        out.push_back(ip);
    }
    ::freeaddrinfo(res);
    return !out.empty();
}

// ---- Connections that live long ----

void netStartup() {
    startSockets();
#if !ZEPRA_OS_WINDOWS
    // TLS writes use write(), which no socket option or send() flag covers
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction current = {};
        if (::sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) ::signal(SIGPIPE, SIG_IGN);
    });
#endif
}

bool isIpLiteral(const std::string& text) {
    unsigned char buffer[sizeof(in6_addr)];
    return inet_pton(AF_INET, text.c_str(), buffer) == 1 || inet_pton(AF_INET6, text.c_str(), buffer) == 1;
}

Socket tcpConnectBegin(const std::string& address, uint16_t port, bool& pending) {
    pending = false;
    sockaddr_storage storage;
    socklen_t length = 0;
    int family = AF_INET;
    if (!socketAddress(address, port, storage, length, family)) return kNoSocket;
    const Socket s = newTcpSocket(family);
    if (s < 0) return kNoSocket;
    setNonBlocking(native(s), true);
    if (::connect(native(s), reinterpret_cast<sockaddr*>(&storage), length) == 0) return s;
    if (connectPending(lastError())) {
        pending = true;
        return s;
    }
    closeNative(native(s));
    return kNoSocket;
}

bool tcpConnectEnd(Socket s) {
    if (s < 0 || pendingConnectError(s) != 0) return false;
    setNonBlocking(native(s), false);
    int on = 1;
    ::setsockopt(native(s), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<OptionValue>(&on), sizeof(on));
    return true;
}

void setTimeouts(Socket s, int readMs, int writeMs) {
#if ZEPRA_OS_WINDOWS
    // Winsock takes the timeout as a DWORD of milliseconds
    DWORD ms = static_cast<DWORD>(readMs);
    ::setsockopt(native(s), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
    ms = static_cast<DWORD>(writeMs);
    ::setsockopt(native(s), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
    struct timeval tv;
    tv.tv_sec = readMs / 1000;
    tv.tv_usec = (readMs % 1000) * 1000;
    ::setsockopt(native(s), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = writeMs / 1000;
    tv.tv_usec = (writeMs % 1000) * 1000;
    ::setsockopt(native(s), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

void setBlocking(Socket s, bool on) {
    if (s >= 0) setNonBlocking(native(s), !on);
}

void shutdown(Socket s) {
    if (s < 0) return;
#if ZEPRA_OS_WINDOWS
    ::shutdown(native(s), SD_BOTH);
#else
    ::shutdown(native(s), SHUT_RDWR);
#endif
}

WakeChannel::WakeChannel() { valid_ = openWakeChannel(read_, write_); }

WakeChannel::~WakeChannel() {
    if (!valid_) return;
    closeNative(native(read_));
    closeNative(native(write_));
}

void WakeChannel::wake() {
    if (valid_) writeWakeByte(write_);
}

int waitSocket(Socket s, bool forWrite, WakeChannel* wake, int timeoutMs) {
    const Socket wakeEnd = wake && wake->valid_ ? wake->read_ : kNoSocket;
    const int ready = waitFor(s, forWrite, wakeEnd, timeoutMs);
    if (ready == kWaitInterrupted) return 0;
    if (ready > 0 && (ready & kWaitWoken)) drainWake(wakeEnd);
    return ready;
}

} // namespace zepra::os
