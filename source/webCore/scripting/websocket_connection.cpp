// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file websocket_connection.cpp
 * @brief The WebSocket protocol's client side (RFC 6455) over a TCP or TLS socket
 *
 * One thread per connection. It sleeps in poll() on the socket and on a
 * pipe; send(), close() and abandon() write a byte to the pipe so the thread
 * picks their work up. Socket writes are blocking with a timeout, so a peer
 * that stops reading cannot hold the thread for ever.
 */

#include "scripting/websocket_connection.hpp"
#include "scripting/page_url.hpp"

#include "dns_resolver.hpp"
#include "ssl_context.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <map>
#include <random>
#include <thread>

namespace Zepra::WebCore {

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kMaxHandshakeBytes = 64 * 1024;
constexpr uint64_t kMaxMessageBytes = uint64_t(128) * 1024 * 1024;
constexpr int kReadTimeoutMs = 5000;     // a blocked read gives up, and is tried again
constexpr int kWriteTimeoutMs = 30000;   // a peer that takes nothing for this long is gone
constexpr int kLingerMs = 1000;          // after the closing handshake, for the server to close TCP

constexpr uint8_t kOpContinuation = 0x0, kOpText = 0x1, kOpBinary = 0x2, kOpClose = 0x8, kOpPing = 0x9,
                  kOpPong = 0xA;

// ---- SHA-1 and base64, for Sec-WebSocket-Key and Sec-WebSocket-Accept ----

uint32_t rotl(uint32_t value, int bits) { return (value << bits) | (value >> (32 - bits)); }

std::string sha1(const std::string& input) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    std::string data = input;
    const uint64_t bitLength = static_cast<uint64_t>(input.size()) * 8;
    data.push_back(static_cast<char>(0x80));
    while (data.size() % 64 != 56) data.push_back('\0');
    for (int shift = 56; shift >= 0; shift -= 8) data.push_back(static_cast<char>((bitLength >> shift) & 0xFF));
    for (size_t block = 0; block < data.size(); block += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const auto* p = reinterpret_cast<const uint8_t*>(data.data() + block + i * 4);
            w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            const uint32_t next = rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl(b, 30); b = a; a = next;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    std::string digest;
    for (uint32_t word : h) {
        for (int shift = 24; shift >= 0; shift -= 8) digest.push_back(static_cast<char>((word >> shift) & 0xFF));
    }
    return digest;
}

std::string base64(const std::string& bytes) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const uint32_t n = (uint32_t(uint8_t(bytes[i])) << 16) | (uint32_t(uint8_t(bytes[i + 1])) << 8) |
                           uint32_t(uint8_t(bytes[i + 2]));
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += kAlphabet[n & 63];
    }
    if (i + 1 == bytes.size()) {
        const uint32_t n = uint32_t(uint8_t(bytes[i])) << 16;
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += "==";
    } else if (i + 2 == bytes.size()) {
        const uint32_t n = (uint32_t(uint8_t(bytes[i])) << 16) | (uint32_t(uint8_t(bytes[i + 1])) << 8);
        out += kAlphabet[(n >> 18) & 63];
        out += kAlphabet[(n >> 12) & 63];
        out += kAlphabet[(n >> 6) & 63];
        out += '=';
    }
    return out;
}

/// Unpredictable bytes: the handshake key and every frame's masking key
void randomBytes(uint8_t* out, size_t count) {
    static thread_local std::random_device device;
    for (size_t i = 0; i < count; i += 4) {
        const uint32_t value = device();
        for (size_t j = 0; j < 4 && i + j < count; ++j) out[i + j] = static_cast<uint8_t>(value >> (8 * j));
    }
}

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

std::string trim(const std::string& text) {
    size_t begin = 0, end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
    return text.substr(begin, end - begin);
}

/// Whether the comma-separated header `value` has `token` (case-insensitive)
bool hasToken(const std::string& value, const std::string& token) {
    size_t start = 0;
    while (start <= value.size()) {
        size_t comma = value.find(',', start);
        if (comma == std::string::npos) comma = value.size();
        if (lower(trim(value.substr(start, comma - start))) == token) return true;
        start = comma + 1;
    }
    return false;
}

int msUntil(Clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left <= 0 ? 0 : static_cast<int>(std::min<long long>(left, 60000));
}

void setTimeouts(int fd, int readMs, int writeMs) {
    struct timeval tv;
    tv.tv_sec = readMs / 1000;
    tv.tv_usec = (readMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tv.tv_sec = writeMs / 1000;
    tv.tv_usec = (writeMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void drainPipe(int fd) {
    char sink[64];
    while (::read(fd, sink, sizeof(sink)) > 0) {}
}

/// A write to a socket the peer closed must fail, not end the process (TLS writes use write())
void ignoreSigpipe() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction current = {};
        if (sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
    });
}

/// Where a ws(s) URL leads
struct Target {
    bool secure = false;
    std::string host;        // for DNS and TLS: IPv6 without brackets
    std::string hostHeader;  // Host: with brackets, and the port when it is not the default
    int port = 80;
    std::string resource;    // path and query
};

bool parseTarget(const std::string& url, Target& target) {
    const PageUrl parsed = PageUrl::parse(url);
    if (!parsed.valid || (parsed.protocol != "ws:" && parsed.protocol != "wss:") || parsed.hostname.empty()) {
        return false;
    }
    target.secure = parsed.protocol == "wss:";
    target.port = target.secure ? 443 : 80;
    if (!parsed.port.empty()) {
        int port = 0;
        for (char c : parsed.port) {
            if (c < '0' || c > '9' || port > 65535) return false;
            port = port * 10 + (c - '0');
        }
        if (port <= 0 || port > 65535) return false;
        target.port = port;
    }
    target.host = parsed.hostname;
    if (target.host.size() > 2 && target.host.front() == '[' && target.host.back() == ']') {
        target.host = target.host.substr(1, target.host.size() - 2);
    }
    target.hostHeader = parsed.host();
    target.resource = parsed.pathname.empty() ? "/" : parsed.pathname;
    if (parsed.hasQuery) target.resource += "?" + parsed.query;
    // Both go into the request as they are: nothing in them may end a line or a field
    for (const std::string* part : {&target.hostHeader, &target.resource}) {
        for (unsigned char c : *part) {
            if (c <= 0x20 || c == 0x7F) return false;
        }
    }
    return true;
}

/// Whether `value` can be a header's value: it has no line break and no NUL
bool isHeaderValue(const std::string& value) {
    return value.find_first_of(std::string("\r\n\0", 3)) == std::string::npos;
}

/// The socket, plain or under TLS
struct Wire {
    int fd = -1;
    std::unique_ptr<Zepra::Networking::SSLContext::SSLSocket> tls;

    ~Wire() { shut(); }

    /// Decrypted bytes that poll() cannot see
    bool hasBuffered() const { return tls && tls->pending() > 0; }

    /// Bytes read; 0 when nothing came this time; -1 when the peer closed or the read failed
    int read(char* buffer, size_t size) {
        if (tls) {
            const auto started = Clock::now();
            const int n = tls->read(buffer, size);
            if (n > 0) return n;
            if (n < 0) return -1;
            // 0 is either the end of the stream or a read that timed out
            // inside a TLS record; only the second takes the read timeout
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
            return waited >= kReadTimeoutMs * 4 / 5 ? 0 : -1;
        }
        for (;;) {
            const ssize_t n = ::recv(fd, buffer, size, 0);
            if (n > 0) return static_cast<int>(n);
            if (n == 0) return -1;
            if (errno == EINTR) continue;
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
        }
    }

    bool writeAll(const char* data, size_t size) {
        size_t sent = 0;
        while (sent < size) {
            if (tls) {
                const int n = tls->write(data + sent, std::min<size_t>(size - sent, 16 * 1024));
                if (n <= 0) return false;
                sent += static_cast<size_t>(n);
                continue;
            }
            const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                return false;
            }
        }
        return true;
    }

    void shut() {
        if (tls) {
            tls->close();
            tls.reset();
        }
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
            fd = -1;
        }
    }
};

/// A connected socket to `address`, or -1. `wakeFd` becoming readable and
/// `cancelled` saying so stops the attempt.
int connectAddress(const std::string& address, int port, Clock::time_point deadline, int wakeFd,
                   const std::function<bool()>& cancelled) {
    sockaddr_storage storage{};
    socklen_t length = 0;
    int family = AF_INET;
    if (address.find(':') != std::string::npos) {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&storage);
        if (inet_pton(AF_INET6, address.c_str(), &v6->sin6_addr) != 1) return -1;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(static_cast<uint16_t>(port));
        family = AF_INET6;
        length = sizeof(sockaddr_in6);
    } else {
        auto* v4 = reinterpret_cast<sockaddr_in*>(&storage);
        if (inet_pton(AF_INET, address.c_str(), &v4->sin_addr) != 1) return -1;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(static_cast<uint16_t>(port));
        length = sizeof(sockaddr_in);
    }
    const int fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    bool connected = ::connect(fd, reinterpret_cast<sockaddr*>(&storage), length) == 0;
    if (!connected && errno == EINPROGRESS) {
        while (!cancelled()) {
            const int wait = msUntil(deadline);
            if (wait <= 0) break;
            struct pollfd fds[2] = {{fd, POLLOUT, 0}, {wakeFd, POLLIN, 0}};
            const int ready = ::poll(fds, 2, wait);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) break;
            if (fds[1].revents & POLLIN) drainPipe(wakeFd);
            if (fds[0].revents & (POLLOUT | POLLERR | POLLHUP)) {
                int error = 0;
                socklen_t errorLength = sizeof(error);
                connected = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorLength) == 0 && error == 0;
                break;
            }
        }
    }
    if (!connected) {
        ::close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    return fd;
}

bool isIpLiteral(const std::string& host) {
    unsigned char buffer[sizeof(in6_addr)];
    return inet_pton(AF_INET, host.c_str(), buffer) == 1 || inet_pton(AF_INET6, host.c_str(), buffer) == 1;
}

/// A frame from the client: FIN set, masked
std::string encodeFrame(uint8_t opcode, const std::string& payload) {
    std::string frame;
    frame.reserve(payload.size() + 14);
    frame.push_back(static_cast<char>(0x80 | opcode));
    const uint64_t length = payload.size();
    if (length < 126) {
        frame.push_back(static_cast<char>(0x80 | length));
    } else if (length <= 0xFFFF) {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>(length >> 8));
        frame.push_back(static_cast<char>(length & 0xFF));
    } else {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8) frame.push_back(static_cast<char>((length >> shift) & 0xFF));
    }
    uint8_t mask[4];
    randomBytes(mask, 4);
    frame.append(reinterpret_cast<const char*>(mask), 4);
    const size_t start = frame.size();
    frame.append(payload);
    for (size_t i = 0; i < payload.size(); ++i) frame[start + i] = static_cast<char>(uint8_t(frame[start + i]) ^ mask[i & 3]);
    return frame;
}

/// The response's status line and headers (names in lower case; a name may repeat)
struct HandshakeResponse {
    std::string statusLine;
    std::multimap<std::string, std::string> headers;

    size_t count(const std::string& name) const { return headers.count(name); }
    std::string get(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
};

HandshakeResponse parseHandshake(const std::string& head) {
    HandshakeResponse response;
    size_t start = 0;
    bool first = true;
    while (start < head.size()) {
        size_t end = head.find("\r\n", start);
        if (end == std::string::npos) end = head.size();
        const std::string line = head.substr(start, end - start);
        start = end + 2;
        if (first) {
            response.statusLine = line;
            first = false;
            continue;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        response.headers.emplace(lower(trim(line.substr(0, colon))), trim(line.substr(colon + 1)));
    }
    return response;
}

} // namespace

// ============================================================================
// Protocol helpers
// ============================================================================

std::string WebSocketConnection::acceptFor(const std::string& key) {
    return base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

bool WebSocketConnection::isValidUtf8(const std::string& text) {
    const auto* p = reinterpret_cast<const uint8_t*>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t extra = 0;
        uint8_t lowest = 0x80, highest = 0xBF;   // bounds of the first continuation byte
        if (c >= 0xC2 && c <= 0xDF) {
            extra = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            extra = 2;
            if (c == 0xE0) lowest = 0xA0;         // no overlong forms
            if (c == 0xED) highest = 0x9F;        // no surrogates
        } else if (c >= 0xF0 && c <= 0xF4) {
            extra = 3;
            if (c == 0xF0) lowest = 0x90;
            if (c == 0xF4) highest = 0x8F;        // nothing above U+10FFFF
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        if (p[i + 1] < lowest || p[i + 1] > highest) return false;
        for (size_t k = 2; k <= extra; ++k) {
            if (p[i + k] < 0x80 || p[i + k] > 0xBF) return false;
        }
        i += extra + 1;
    }
    return true;
}

bool WebSocketConnection::isValidCloseCode(int code) {
    if (code >= 3000 && code <= 4999) return true;
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014);
}

// ============================================================================
// The owner's side
// ============================================================================

std::shared_ptr<WebSocketConnection> WebSocketConnection::start(WebSocketRequest request, std::function<void()> notify) {
    std::shared_ptr<WebSocketConnection> connection(new WebSocketConnection());
    connection->request_ = std::move(request);
    connection->notify_ = std::move(notify);
    int fds[2] = {-1, -1};
    if (::pipe(fds) == 0) {
        for (int fd : fds) {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            fcntl(fd, F_SETFD, fcntl(fd, F_GETFD, 0) | FD_CLOEXEC);
        }
        connection->wakeRead_ = fds[0];
        connection->wakeWrite_ = fds[1];
    }
    std::thread([connection] { connection->run(); }).detach();
    return connection;
}

WebSocketConnection::~WebSocketConnection() {
    if (wakeRead_ >= 0) ::close(wakeRead_);
    if (wakeWrite_ >= 0) ::close(wakeWrite_);
}

void WebSocketConnection::wake() {
    if (wakeWrite_ < 0) return;
    const char byte = 1;
    // A full pipe already wakes the thread
    (void)!::write(wakeWrite_, &byte, 1);
}

void WebSocketConnection::send(std::string payload, bool binary) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closeRequested_ || abandoned_.load()) return;
        Outgoing frame;
        frame.opcode = binary ? kOpBinary : kOpText;
        frame.counted = true;
        buffered_.fetch_add(payload.size());
        frame.payload = std::move(payload);
        outgoing_.push_back(std::move(frame));
    }
    wake();
}

void WebSocketConnection::close(int code, const std::string& reason, bool unopened) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closeRequested_) return;
        closeRequested_ = true;
        closeFails_ = unopened;
        closeCode_ = code;
        closeReason_ = reason;
    }
    wake();
}

void WebSocketConnection::abandon() {
    abandoned_.store(true);
    wake();
}

std::vector<WebSocketEvent> WebSocketConnection::takeEvents() {
    std::vector<WebSocketEvent> taken;
    std::lock_guard<std::mutex> lock(mutex_);
    taken.swap(events_);
    return taken;
}

void WebSocketConnection::emit(WebSocketEvent event) {
    if (abandoned_.load()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(std::move(event));
    }
    if (notify_) notify_();
}

// ============================================================================
// The connection's thread
// ============================================================================

void WebSocketConnection::run() {
    ignoreSigpipe();
    Wire wire;
    WebSocketEvent closed;
    closed.kind = WebSocketEvent::Kind::Closed;
    closed.code = 1006;

    // The last thing the thread does: close the socket and say how it ended
    auto finish = [&] {
        wire.shut();
        emit(std::move(closed));
    };
    // RFC 6455 "Fail the WebSocket Connection", before or after it is established
    auto failed = [&](const std::string& why) {
        closed.failed = true;
        closed.error = why;
        closed.code = 1006;
        closed.wasClean = false;
        closed.data.clear();
    };
    auto cancelled = [this]() -> bool {
        if (abandoned_.load()) return true;
        std::lock_guard<std::mutex> lock(mutex_);
        return closeRequested_;
    };
    const char* const kCancelled = "closed before the connection was established";

    Target target;
    if (!parseTarget(request_.url, target)) {
        failed("invalid URL");
        return finish();
    }
    const auto connectDeadline = Clock::now() + std::chrono::milliseconds(request_.connectTimeoutMs);

    // ---- TCP ----
    std::vector<std::string> addresses;
    if (isIpLiteral(target.host)) {
        addresses.push_back(target.host);
    } else {
        Zepra::Networking::DnsResult dns = Zepra::Networking::getDnsResolver().resolve(target.host);
        if (dns.success) addresses = dns.addresses;
    }
    if (cancelled()) {
        failed(kCancelled);
        return finish();
    }
    if (addresses.empty()) {
        failed("could not resolve " + target.host);
        return finish();
    }
    for (const std::string& address : addresses) {
        wire.fd = connectAddress(address, target.port, connectDeadline, wakeRead_, cancelled);
        if (wire.fd >= 0 || cancelled() || msUntil(connectDeadline) <= 0) break;
    }
    if (wire.fd < 0) {
        failed(cancelled() ? kCancelled : "could not connect to " + target.hostHeader);
        return finish();
    }

    // ---- TLS ----
    setTimeouts(wire.fd, std::max(msUntil(connectDeadline), 1000), kWriteTimeoutMs);
    if (target.secure) {
        wire.tls = Zepra::Networking::getSSLContext().createSocket(wire.fd);
        if (!wire.tls || !wire.tls->connect(target.host, target.host + ":" + std::to_string(target.port))) {
            failed("TLS handshake with " + target.hostHeader + " failed");
            return finish();
        }
    }

    // ---- Opening handshake (RFC 6455 section 4.1) ----
    uint8_t nonce[16];
    randomBytes(nonce, sizeof(nonce));
    const std::string key = base64(std::string(reinterpret_cast<const char*>(nonce), sizeof(nonce)));
    std::string handshake = "GET " + target.resource + " HTTP/1.1\r\n"
                            "Host: " + target.hostHeader + "\r\n"
                            "Connection: Upgrade\r\n"
                            "Pragma: no-cache\r\n"
                            "Cache-Control: no-cache\r\n"
                            "Upgrade: websocket\r\n";
    if (!request_.userAgent.empty() && isHeaderValue(request_.userAgent)) handshake += "User-Agent: " + request_.userAgent + "\r\n";
    if (!request_.origin.empty() && isHeaderValue(request_.origin)) handshake += "Origin: " + request_.origin + "\r\n";
    handshake += "Sec-WebSocket-Version: 13\r\n";
    if (!request_.cookies.empty() && isHeaderValue(request_.cookies)) handshake += "Cookie: " + request_.cookies + "\r\n";
    handshake += "Sec-WebSocket-Key: " + key + "\r\n";
    if (!request_.protocols.empty()) {
        std::string list;
        for (const std::string& protocol : request_.protocols) list += (list.empty() ? "" : ", ") + protocol;
        handshake += "Sec-WebSocket-Protocol: " + list + "\r\n";
    }
    handshake += "\r\n";
    if (!wire.writeAll(handshake.data(), handshake.size())) {
        failed("could not send the opening handshake");
        return finish();
    }

    std::string inbuf;
    std::vector<char> chunk(64 * 1024);
    size_t headEnd = std::string::npos;
    while (headEnd == std::string::npos) {
        if (cancelled()) {
            failed(kCancelled);
            return finish();
        }
        if (!wire.hasBuffered()) {
            const int wait = msUntil(connectDeadline);
            if (wait <= 0) {
                failed("the opening handshake timed out");
                return finish();
            }
            struct pollfd fds[2] = {{wire.fd, POLLIN, 0}, {wakeRead_, POLLIN, 0}};
            const int ready = ::poll(fds, 2, wait);
            if (ready < 0 && errno != EINTR) {
                failed("the connection broke during the opening handshake");
                return finish();
            }
            if (ready > 0 && (fds[1].revents & POLLIN)) drainPipe(wakeRead_);
            if (ready <= 0 || !(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        }
        const int n = wire.read(chunk.data(), chunk.size());
        if (n < 0) {
            failed("the server closed the connection during the opening handshake");
            return finish();
        }
        inbuf.append(chunk.data(), static_cast<size_t>(n));
        headEnd = inbuf.find("\r\n\r\n");
        if (headEnd == std::string::npos && inbuf.size() > kMaxHandshakeBytes) {
            failed("the handshake response is too large");
            return finish();
        }
    }
    const HandshakeResponse response = parseHandshake(inbuf.substr(0, headEnd));
    inbuf.erase(0, headEnd + 4);

    WebSocketEvent opened;
    opened.kind = WebSocketEvent::Kind::Open;
    {
        const std::string& status = response.statusLine;
        const bool switching = status.compare(0, 12, "HTTP/1.1 101") == 0 && (status.size() == 12 || status[12] == ' ');
        std::string why;
        if (!switching) {
            why = "unexpected response: " + status.substr(0, 80);
        } else if (lower(response.get("upgrade")) != "websocket") {
            why = "the response has no 'Upgrade: websocket' header";
        } else if (!hasToken(response.get("connection"), "upgrade")) {
            why = "the response has no 'Connection: Upgrade' header";
        } else if (response.count("sec-websocket-accept") != 1 ||
                   response.get("sec-websocket-accept") != acceptFor(key)) {
            why = "the response's Sec-WebSocket-Accept is wrong";
        } else if (response.count("sec-websocket-extensions") > 0 && !response.get("sec-websocket-extensions").empty()) {
            why = "the server chose an extension that was not offered";
        } else if (response.count("sec-websocket-protocol") > 1) {
            why = "the response names more than one subprotocol";
        } else if (response.count("sec-websocket-protocol") == 1) {
            opened.protocol = response.get("sec-websocket-protocol");
            if (std::find(request_.protocols.begin(), request_.protocols.end(), opened.protocol) ==
                request_.protocols.end()) {
                why = "the server chose a subprotocol that was not offered";
            }
        } else if (!request_.protocols.empty()) {
            // The page offered subprotocols and the server took none (WHATWG
            // WebSockets "establish a WebSocket connection", step 11)
            why = "the server chose none of the offered subprotocols";
        }
        if (!why.empty()) {
            failed(why);
            return finish();
        }
    }
    auto range = response.headers.equal_range("set-cookie");
    for (auto it = range.first; it != range.second; ++it) opened.setCookies.push_back(it->second);
    setTimeouts(wire.fd, kReadTimeoutMs, kWriteTimeoutMs);
    emit(std::move(opened));

    // ---- Open: frames in both directions ----
    std::string message;          // a fragmented message so far
    uint8_t messageOpcode = 0;
    bool inMessage = false;
    bool closeSent = false;
    bool closeReceived = false;
    bool done = false;
    Clock::time_point closeDeadline{};   // for the peer's Close after ours
    Clock::time_point lingerDeadline{};  // for the peer to close TCP after both Close frames

    auto sendFrame = [&](uint8_t opcode, const std::string& payload) {
        const std::string frame = encodeFrame(opcode, payload);
        return wire.writeAll(frame.data(), frame.size());
    };
    auto sendClose = [&](int code, const std::string& reason) {
        std::string payload;
        if (code >= 0) {
            payload.push_back(static_cast<char>((code >> 8) & 0xFF));
            payload.push_back(static_cast<char>(code & 0xFF));
            payload += reason.substr(0, 123);
        }
        closeSent = true;
        return sendFrame(kOpClose, payload);
    };
    // Fails an established connection: the peer is told why, then the socket closes
    auto failWith = [&](int code, const std::string& why) {
        if (!closeSent) sendClose(code, "");
        failed(why);
        done = true;
    };
    auto deliver = [&] {
        inMessage = false;
        if (messageOpcode == kOpText && !isValidUtf8(message)) {
            failWith(1007, "a text message is not valid UTF-8");
            return;
        }
        WebSocketEvent event;
        event.kind = messageOpcode == kOpText ? WebSocketEvent::Kind::Text : WebSocketEvent::Kind::Binary;
        event.data = std::move(message);
        message.clear();
        emit(std::move(event));
    };
    // One frame of `inbuf` from `pos`; false when the rest must be waited for, or the connection is done
    auto takeFrame = [&](size_t& pos) -> bool {
        const size_t available = inbuf.size() - pos;
        if (available < 2) return false;
        const uint8_t b0 = static_cast<uint8_t>(inbuf[pos]);
        const uint8_t b1 = static_cast<uint8_t>(inbuf[pos + 1]);
        const bool fin = (b0 & 0x80) != 0;
        const uint8_t opcode = b0 & 0x0F;
        const bool control = (opcode & 0x08) != 0;
        if (b0 & 0x70) return failWith(1002, "a frame has reserved bits set"), false;
        if (b1 & 0x80) return failWith(1002, "the server sent a masked frame"), false;
        if ((!control && opcode > kOpBinary) || (control && opcode > kOpPong)) {
            return failWith(1002, "a frame has an unknown opcode"), false;
        }
        uint64_t length = b1 & 0x7F;
        size_t header = 2;
        if (control && (length > 125 || !fin)) return failWith(1002, "a control frame is fragmented or too long"), false;
        if (length == 126) {
            if (available < 4) return false;
            length = (uint64_t(uint8_t(inbuf[pos + 2])) << 8) | uint64_t(uint8_t(inbuf[pos + 3]));
            header = 4;
            if (length < 126) return failWith(1002, "a frame length is not in its shortest form"), false;
        } else if (length == 127) {
            if (available < 10) return false;
            length = 0;
            for (int i = 0; i < 8; ++i) length = (length << 8) | uint64_t(uint8_t(inbuf[pos + 2 + i]));
            header = 10;
            if ((length >> 63) != 0 || length <= 0xFFFF) {
                return failWith(1002, "a frame length is not in its shortest form"), false;
            }
        }
        if (!control) {
            if (opcode == kOpContinuation && !inMessage) return failWith(1002, "a continuation frame continues nothing"), false;
            if (opcode != kOpContinuation && inMessage) return failWith(1002, "a new message began inside a fragmented one"), false;
            if (length > kMaxMessageBytes || message.size() + length > kMaxMessageBytes) {
                return failWith(1009, "a message is too large"), false;
            }
        }
        if (available - header < length) return false;
        std::string payload = inbuf.substr(pos + header, static_cast<size_t>(length));
        pos += header + static_cast<size_t>(length);

        switch (opcode) {
            case kOpContinuation:
                message += payload;
                if (fin) deliver();
                break;
            case kOpText:
            case kOpBinary:
                inMessage = true;
                messageOpcode = opcode;
                message = std::move(payload);
                if (fin) deliver();
                break;
            case kOpPing:
                if (!closeSent && !sendFrame(kOpPong, payload)) {
                    failed("the connection broke");
                    done = true;
                }
                break;
            case kOpPong:
                break;
            case kOpClose: {
                closeReceived = true;
                int code = -1;
                std::string reason;
                if (payload.size() == 1) return failWith(1002, "a Close frame has half a code"), false;
                if (payload.size() >= 2) {
                    code = (int(uint8_t(payload[0])) << 8) | int(uint8_t(payload[1]));
                    reason = payload.substr(2);
                    if (!isValidCloseCode(code)) return failWith(1002, "a Close frame has an invalid code"), false;
                    if (!isValidUtf8(reason)) return failWith(1007, "a Close frame's reason is not valid UTF-8"), false;
                }
                // The answer to the peer's Close echoes its code
                const bool peerStarted = !closeSent;
                const bool answered = closeSent || sendClose(code, "");
                closed.code = code >= 0 ? static_cast<uint16_t>(code) : 1005;
                closed.data = reason;
                closed.wasClean = answered;
                lingerDeadline = Clock::now() + std::chrono::milliseconds(kLingerMs);
                if (peerStarted) {
                    WebSocketEvent closing;
                    closing.kind = WebSocketEvent::Kind::Closing;
                    emit(std::move(closing));
                }
                break;
            }
            default:
                break;
        }
        return !done && !closeReceived;
    };
    auto takeFrames = [&] {
        size_t pos = 0;
        while (takeFrame(pos)) {}
        if (pos > 0) inbuf.erase(0, pos);
    };

    // Frames that came in the same read as the handshake response
    takeFrames();

    while (!done) {
        if (abandoned_.load()) {
            if (!closeSent) sendClose(1001, "");
            break;
        }
        // What the owner asked for since the last round
        std::deque<Outgoing> toSend;
        bool wantClose = false;
        bool wantFail = false;
        int wantCode = -1;
        std::string wantReason;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            toSend.swap(outgoing_);
            if (closeRequested_ && !closeSent) {
                wantClose = true;
                wantFail = closeFails_;
                wantCode = closeCode_;
                wantReason = closeReason_;
            }
        }
        if (wantFail) {
            // The owner closed it while it still took it for connecting
            failed(kCancelled);
            break;
        }
        for (Outgoing& frame : toSend) {
            if (closeSent) break;   // nothing follows a Close frame; the bytes stay counted
            const bool sent = sendFrame(frame.opcode, frame.payload);
            if (!sent) {
                failed("the connection broke");
                done = true;
                break;
            }
            if (frame.counted) buffered_.fetch_sub(frame.payload.size());
        }
        if (done) break;
        if (wantClose) {
            if (!sendClose(wantCode, wantReason)) break;   // gone already: closed without a Close frame
            closeDeadline = Clock::now() + std::chrono::milliseconds(request_.closeTimeoutMs);
        }

        // Nothing to wait for but the peer and the pipe, which wakes the thread for the owner
        int wait = wakeRead_ >= 0 ? -1 : 1000;
        if (closeReceived) {
            wait = msUntil(lingerDeadline);
            if (wait <= 0) break;
        } else if (closeSent) {
            wait = msUntil(closeDeadline);
            if (wait <= 0) break;   // the peer never answered: not a clean close
        }
        if (!wire.hasBuffered()) {
            struct pollfd fds[2] = {{wire.fd, POLLIN, 0}, {wakeRead_, POLLIN, 0}};
            const int ready = ::poll(fds, 2, wait);
            if (ready < 0 && errno != EINTR) break;
            if (ready > 0 && (fds[1].revents & POLLIN)) drainPipe(wakeRead_);
            if (ready <= 0 || !(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        }
        const int n = wire.read(chunk.data(), chunk.size());
        if (n < 0) break;           // TCP closed; `closed` says whether a Close frame came first
        if (n == 0 || closeReceived) continue;
        inbuf.append(chunk.data(), static_cast<size_t>(n));
        takeFrames();
    }
    finish();
}

} // namespace Zepra::WebCore
