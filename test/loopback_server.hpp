// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file loopback_server.hpp
 * @brief A server on this machine for the tests of WebSocket and EventSource
 */

#pragma once

#include "scripting/websocket_connection.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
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
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <unistd.h>
#endif

namespace LoopbackServer {

inline constexpr int kOpContinuation = 0x0, kOpText = 0x1, kOpBinary = 0x2, kOpClose = 0x8, kOpPing = 0x9, kOpPong = 0xA;

/// How long a test waits for something that should happen at once
inline constexpr int kPatienceMs = 10000;

// ---- The platform's sockets, for the server below. A socket is an int on
// both: Windows hands out small handle values, and INVALID_SOCKET becomes -1.

#ifdef _WIN32

/// Winsock needs starting before the first socket of the process
struct SocketsStarted {
    SocketsStarted() {
        WSADATA data;
        (void)WSAStartup(MAKEWORD(2, 2), &data);
    }
};
inline const SocketsStarted socketsStarted;

inline SOCKET handleOf(int fd) { return static_cast<SOCKET>(fd); }

inline int newListener() { return static_cast<int>(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)); }
/// Not on Windows, where SO_REUSEADDR lets two programs listen on one port
inline void allowAddressReuse(int) {}
inline int acceptConnection(int listener) { return static_cast<int>(::accept(handleOf(listener), nullptr, nullptr)); }

inline long long socketRecv(int fd, void* out, size_t count) {
    return ::recv(handleOf(fd), static_cast<char*>(out), static_cast<int>(count), 0);
}
inline long long socketSend(int fd, const char* data, size_t count) {
    return ::send(handleOf(fd), data, static_cast<int>(count < (size_t(1) << 30) ? count : (size_t(1) << 30)), 0);
}

/// Ends the connection for both sides, and a read that waits on it in another thread
inline void shutdownSocket(int fd) {
    ::shutdown(handleOf(fd), SD_BOTH);
    CancelIoEx(reinterpret_cast<HANDLE>(handleOf(fd)), nullptr);
}
inline void closeSocket(int fd) { ::closesocket(handleOf(fd)); }

inline void setReceiveTimeout(int fd, int ms) {
    DWORD timeout = static_cast<DWORD>(ms);
    setsockopt(handleOf(fd), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
}

/// 1 when `fd` can be read (a listener: has a connection), 0 when not yet, -1 when it broke
inline int waitReadable(int fd, int ms) {
    WSAPOLLFD waiting{};
    waiting.fd = handleOf(fd);
    waiting.events = POLLIN;
    const int ready = ::WSAPoll(&waiting, 1, ms);
    if (ready > 0) return (waiting.revents & POLLIN) ? 1 : -1;
    return 0;
}

#else

inline int newListener() { return ::socket(AF_INET, SOCK_STREAM, 0); }
inline void allowAddressReuse(int fd) {
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
}
inline int acceptConnection(int listener) { return ::accept(listener, nullptr, nullptr); }

inline long long socketRecv(int fd, void* out, size_t count) { return ::recv(fd, out, count, 0); }
inline long long socketSend(int fd, const char* data, size_t count) { return ::send(fd, data, count, MSG_NOSIGNAL); }

inline void shutdownSocket(int fd) { ::shutdown(fd, SHUT_RDWR); }
inline void closeSocket(int fd) { ::close(fd); }

inline void setReceiveTimeout(int fd, int ms) {
    struct timeval patience;
    patience.tv_sec = ms / 1000;
    patience.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
}

/// 1 when `fd` can be read (a listener: has a connection), 0 when not yet, -1 when it broke
inline int waitReadable(int fd, int ms) {
    struct pollfd waiting = {fd, POLLIN, 0};
    const int ready = ::poll(&waiting, 1, ms);
    if (ready > 0) return (waiting.revents & POLLIN) ? 1 : -1;
    return 0;
}

#endif

struct Frame {
    bool ok = false;        ///< false: the connection ended or broke
    bool fin = false;
    bool masked = false;
    int opcode = 0;
    std::string payload;    ///< unmasked
};

/// A Close frame's payload as "code reason"; "empty" without a code
inline std::string describeClose(const std::string& payload) {
    if (payload.size() < 2) return "empty";
    const int code = (static_cast<unsigned char>(payload[0]) << 8) | static_cast<unsigned char>(payload[1]);
    return std::to_string(code) + " " + payload.substr(2);
}

/// The server's end of one connection
class Peer {
public:
    explicit Peer(int fd) : fd_(fd) {}

    int fd() const { return fd_; }

    std::string head;   ///< the request's line and headers

    /// Reads the request up to its blank line
    bool readHead() {
        char c = 0;
        while (head.size() < 16384) {
            if (socketRecv(fd_, &c, 1) != 1) return false;
            head.push_back(c);
            if (head.size() >= 4 && head.compare(head.size() - 4, 4, "\r\n\r\n") == 0) return true;
        }
        return false;
    }

    /// The value of the request's header `name` (as written here); empty when absent
    std::string header(const std::string& name) const {
        const std::string start = "\r\n" + name + ": ";
        const size_t at = head.find(start);
        if (at == std::string::npos) return std::string();
        const size_t from = at + start.size();
        return head.substr(from, head.find("\r\n", from) - from);
    }

    /// Whether the client ends the connection within the time; what it sends meanwhile is dropped
    bool clientLeaves(int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            char dropped[4096];
            if (waitReadable(fd_, 20) != 0 && socketRecv(fd_, dropped, sizeof(dropped)) <= 0) return true;
        }
        return false;
    }

    /// False when the client has gone
    bool sendRaw(const std::string& bytes) {
        size_t sent = 0;
        while (sent < bytes.size()) {
            const long long n = socketSend(fd_, bytes.data() + sent, bytes.size() - sent);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    /// Answers the opening handshake; `extraHeaders` are whole lines, each ending in CRLF
    void accept(const std::string& extraHeaders = std::string()) {
        sendRaw("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Accept: " + Zepra::WebCore::WebSocketConnection::acceptFor(header("Sec-WebSocket-Key")) + "\r\n" +
                extraHeaders + "\r\n");
    }

    /// A frame from the server: not masked
    void sendFrame(int opcode, const std::string& payload, bool fin = true) {
        std::string frame;
        frame.push_back(static_cast<char>((fin ? 0x80 : 0) | opcode));
        const uint64_t length = payload.size();
        if (length < 126) {
            frame.push_back(static_cast<char>(length));
        } else if (length <= 0xFFFF) {
            frame.push_back(126);
            frame.push_back(static_cast<char>(length >> 8));
            frame.push_back(static_cast<char>(length & 0xFF));
        } else {
            frame.push_back(127);
            for (int shift = 56; shift >= 0; shift -= 8) frame.push_back(static_cast<char>((length >> shift) & 0xFF));
        }
        sendRaw(frame + payload);
    }

    void sendClose(int code, const std::string& reason) {
        std::string payload;
        payload.push_back(static_cast<char>(code >> 8));
        payload.push_back(static_cast<char>(code & 0xFF));
        sendFrame(kOpClose, payload + reason);
    }

    Frame readFrame() {
        Frame frame;
        unsigned char start[2];
        if (!readExactly(start, 2)) return frame;
        frame.fin = (start[0] & 0x80) != 0;
        frame.opcode = start[0] & 0x0F;
        frame.masked = (start[1] & 0x80) != 0;
        uint64_t length = start[1] & 0x7F;
        if (length == 126) {
            unsigned char more[2];
            if (!readExactly(more, 2)) return frame;
            length = (uint64_t(more[0]) << 8) | more[1];
        } else if (length == 127) {
            unsigned char more[8];
            if (!readExactly(more, 8)) return frame;
            length = 0;
            for (unsigned char byte : more) length = (length << 8) | byte;
        }
        unsigned char mask[4] = {0, 0, 0, 0};
        if (frame.masked && !readExactly(mask, 4)) return frame;
        if (length > (uint64_t(1) << 24)) return frame;
        frame.payload.resize(static_cast<size_t>(length));
        if (length > 0 && !readExactly(reinterpret_cast<unsigned char*>(&frame.payload[0]), frame.payload.size())) {
            return frame;
        }
        for (size_t i = 0; i < frame.payload.size(); ++i) {
            frame.payload[i] = static_cast<char>(static_cast<unsigned char>(frame.payload[i]) ^ mask[i & 3]);
        }
        frame.ok = true;
        return frame;
    }

private:
    bool readExactly(unsigned char* out, size_t count) {
        size_t got = 0;
        while (got < count) {
            const long long n = socketRecv(fd_, out + got, count - got);
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return true;
    }

    int fd_;
};

/// A server on the loopback interface that takes `connections` clients, one
/// after the other, reads the head of each one's request and leaves the rest
/// to `handler`, on a thread of its own. What the handler notes is read after
/// join(). `readsHead` false: the handler gets the connection as it is, for
/// what is no HTTP.
class Server {
public:
    explicit Server(std::function<void(Peer&)> handler, int connections = 1, bool readsHead = true)
        : handler_(std::move(handler)), connections_(connections), readsHead_(readsHead) {
        listener_ = newListener();
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        allowAddressReuse(listener_);
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
            ::listen(listener_, 4) == 0) {
            socklen_t length = sizeof(address);
            getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
            port_ = ntohs(address.sin_port);
        }
        thread_ = std::thread([this] {
            for (int i = 0; i < connections_ && !stopping_.load(); ++i) serve();
        });
    }

    ~Server() {
        // A test that gave up must not wait for a connection or for the handler's reads
        stopping_.store(true);
        const int connection = connection_.load();
        if (connection >= 0) shutdownSocket(connection);
        shutdownSocket(listener_);
        join();
        closeSocket(listener_);
    }

    int port() const { return port_; }
    /// "http://127.0.0.1:port"
    std::string origin() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::string url(const std::string& path = "/") const {
        return "ws://127.0.0.1:" + std::to_string(port_) + path;
    }
    /// Waits until the handler has returned and the connection is closed
    void join() {
        if (thread_.joinable()) thread_.join();
    }

private:
    void serve() {
        // In short waits: a client that never connected must not hold the test up
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPatienceMs);
        for (;;) {
            if (stopping_.load() || std::chrono::steady_clock::now() >= end) return;
            const int ready = waitReadable(listener_, 20);
            if (ready > 0) break;
            if (ready < 0) return;   // the listener was shut down
        }
        const int fd = acceptConnection(listener_);
        if (fd < 0) return;
        setReceiveTimeout(fd, kPatienceMs);
        connection_.store(fd);
        Peer peer(fd);
        if (!readsHead_ || peer.readHead()) handler_(peer);
        connection_.store(-1);
        shutdownSocket(fd);
        closeSocket(fd);
    }

    std::function<void(Peer&)> handler_;
    const int connections_;
    const bool readsHead_;
    int listener_ = -1;
    int port_ = 0;
    std::atomic<int> connection_{-1};
    std::atomic<bool> stopping_{false};
    std::thread thread_;
};

/// Answers a TLS ClientHello with a handshake that never gets anywhere, a byte
/// at a time, until the client leaves or the test gives up
inline void neverEndingTls(Peer& peer) {
    peer.sendRaw(std::string("\x16\x03\x03\x40\x00\x02\x00\x3f\xfc", 9));
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPatienceMs);
    while (std::chrono::steady_clock::now() < end && !peer.clientLeaves(20)) peer.sendRaw(std::string(1, '\0'));
}

/// Accepts a WebSocket, then sends every message back and answers a Close with its own payload
inline void echo(Peer& peer) {
    peer.accept();
    for (;;) {
        Frame frame = peer.readFrame();
        if (!frame.ok) return;
        if (frame.opcode == kOpClose) {
            peer.sendFrame(kOpClose, frame.payload);
            return;
        }
        if (frame.opcode == kOpText || frame.opcode == kOpBinary) peer.sendFrame(frame.opcode, frame.payload);
    }
}

} // namespace LoopbackServer
