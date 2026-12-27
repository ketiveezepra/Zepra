// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_stream.cpp
 * @brief The network side of EventSource. See eventsource_stream.hpp
 */

#include "scripting/eventsource_stream.hpp"
#include "scripting/page_url.hpp"

#include "cookie_manager.hpp"
#include "dns_resolver.hpp"
#include "hsts_store.hpp"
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
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <ctime>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

namespace Zepra::WebCore {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kConnectTimeoutMs = 30000;
constexpr int kReadTimeoutMs = 5000;      // a read blocked inside a TLS record gives up, and is tried again
constexpr int kWriteTimeoutMs = 30000;
constexpr int kAbortPollMs = 250;         // how often a quiet stream looks whether the page still wants it
constexpr int kMaxRedirects = 20;         // Fetch, HTTP-redirect fetch
constexpr size_t kMaxHeadBytes = 256 * 1024;
constexpr int kMaxStreams = 256;          // streams (threads) at a time, all pages together

std::atomic<int> g_liveStreams{0};

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

std::string trim(const std::string& text) {
    const char* const space = " \t\r\n";
    const size_t first = text.find_first_not_of(space);
    if (first == std::string::npos) return std::string();
    const size_t last = text.find_last_not_of(space);
    return text.substr(first, last - first + 1);
}

/// Whether a comma-separated header value names `token`
bool hasToken(const std::string& value, const std::string& token) {
    size_t start = 0;
    while (start <= value.size()) {
        size_t end = value.find(',', start);
        if (end == std::string::npos) end = value.size();
        if (lower(trim(value.substr(start, end - start))) == token) return true;
        start = end + 1;
    }
    return false;
}

/// A write to a socket the peer closed must fail, not end the process (TLS writes use write())
void ignoreSigpipe() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction current = {};
        if (sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
    });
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

/// The socket, plain or under TLS
struct Wire {
    int fd = -1;
    std::unique_ptr<Zepra::Networking::SSLContext::SSLSocket> tls;

    ~Wire() { shut(); }

    /// Bytes read; 0 when nothing came within `waitMs`; -1 when the peer closed or the read failed
    int read(char* buffer, size_t size, int waitMs) {
        // Decrypted bytes wait where poll() cannot see them
        if (!(tls && tls->pending() > 0)) {
            struct pollfd waiting = {fd, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, waitMs);
            if (ready < 0) return errno == EINTR ? 0 : -1;
            if (ready == 0) return 0;
        }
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

/// A connected socket to `address`, or -1. `cancelled` saying so stops the attempt.
int connectAddress(const std::string& address, int port, Clock::time_point deadline,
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
    const int fd = ::socket(family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    bool connected = ::connect(fd, reinterpret_cast<sockaddr*>(&storage), length) == 0;
    if (!connected && errno == EINPROGRESS) {
        while (!cancelled()) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) break;
            struct pollfd waiting = {fd, POLLOUT, 0};
            const int ready = ::poll(&waiting, 1, static_cast<int>(std::min<long long>(left, kAbortPollMs)));
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) break;
            if (ready == 0) continue;
            int error = 0;
            socklen_t errorLength = sizeof(error);
            connected = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorLength) == 0 && error == 0;
            break;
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

/// The port of an http(s) URL, or 0 when it is not a port
int portOf(const PageUrl& url) {
    if (url.port.empty()) return url.protocol == "https:" ? 443 : 80;
    int port = 0;
    for (char c : url.port) {
        if (c < '0' || c > '9' || port > 65535) return 0;
        port = port * 10 + (c - '0');
    }
    return port > 65535 ? 0 : port;
}

/// `text` with the bytes that may not stand on a request line percent-encoded
std::string encodeTarget(const std::string& text) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (c <= 0x20 || c >= 0x7F) {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

/// Whether `host` can stand in a Host header: no spaces or control characters
bool isHeaderSafeHost(const std::string& host) {
    for (unsigned char c : host) {
        if (c <= 0x20 || c == 0x7F) return false;
    }
    return !host.empty();
}

bool isRedirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/// One stream from request to end; runs on the stream's own thread
void runStream(const FetchRequest& request, const EventStreamCallbacks& callbacks, const EventStreamPolicy& policy) {
    const std::shared_ptr<std::atomic<bool>> aborted = request.aborted;
    const auto cancelled = [&aborted] { return aborted && aborted->load(); };
    // No response arrived: the one report there is
    const auto fail = [&](const std::string& why) {
        if (cancelled() || !callbacks.opened) return;
        FetchResponse none;
        none.error = why;
        callbacks.opened(std::move(none));
    };

    const std::string pageUrl = request.initiator;
    const PageUrl page = PageUrl::parse(pageUrl);
    const std::string pageOrigin = page.valid ? page.origin() : std::string("null");

    std::string url = request.url;
    // Fetch's tainted origin flag: a redirect left an origin that was not
    // the page's own. The request's origin is "null" from then on.
    bool tainted = false;
    Wire wire;
    HttpStreamDecoder decoder;
    std::string body;   // body bytes that arrived with the head
    std::string requestOrigin;

    for (int hop = 0;; hop++) {
        if (cancelled()) return;
        if (hop > kMaxRedirects) return fail("Too many redirects");
        // A host that asked for https gets https
        if (url.compare(0, 5, "http:") == 0) {
            url = Zepra::Networking::getHstsStore().upgradeUrl(url, static_cast<int64_t>(std::time(nullptr)));
        }
        const PageUrl target = PageUrl::parse(url);
        if (!target.valid || (target.protocol != "http:" && target.protocol != "https:") || target.hostname.empty()) {
            return fail("Not an HTTP(S) URL: " + url);
        }
        const int port = portOf(target);
        if (port <= 0) return fail("Invalid port in " + url);
        if (!isHeaderSafeHost(target.hostname)) return fail("Invalid host in " + url);
        const bool allowed = policy.mayLoad ? policy.mayLoad(pageUrl, url)
                                            : !(page.valid && page.protocol == "https:" && target.protocol == "http:");
        if (!allowed) return fail("Not allowed to load " + url);

        const bool crossOrigin = target.origin() != pageOrigin || pageOrigin == "null";
        if (crossOrigin && request.mode == "same-origin") return fail("Mode 'same-origin' does not allow " + url);
        // Once the request has left the page's origin the response is judged by CORS
        const bool cors = crossOrigin || tainted;
        const bool withCredentials = request.credentials == "include" || (!cors && request.credentials != "omit");
        requestOrigin = tainted ? std::string("null") : pageOrigin;

        // ---- Connect ----
        std::string host = target.hostname;
        if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
        std::vector<std::string> addresses;
        if (isIpLiteral(host)) {
            addresses.push_back(host);
        } else {
            const Zepra::Networking::DnsResult found = Zepra::Networking::getDnsResolver().resolve(host);
            if (found.success) addresses = found.addresses;
        }
        if (cancelled()) return;
        if (addresses.empty()) return fail("Could not resolve " + host);
        const auto deadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
        wire.shut();
        for (const std::string& address : addresses) {
            wire.fd = connectAddress(address, port, deadline, cancelled);
            if (wire.fd >= 0 || cancelled()) break;
        }
        if (cancelled()) return;
        if (wire.fd < 0) return fail("Could not connect to " + target.host());
        setTimeouts(wire.fd, kConnectTimeoutMs, kWriteTimeoutMs);
        if (target.protocol == "https:") {
            wire.tls = Zepra::Networking::getSSLContext().createSocket(wire.fd);
            if (!wire.tls || !wire.tls->connect(host, host + ":" + std::to_string(port))) {
                return fail("TLS handshake with " + target.host() + " failed");
            }
        }
        setTimeouts(wire.fd, kReadTimeoutMs, kWriteTimeoutMs);

        // ---- Request ----
        std::string resource = target.pathname.empty() ? std::string("/") : target.pathname;
        if (target.hasQuery) resource += "?" + target.query;
        std::string head = "GET " + encodeTarget(resource) + " HTTP/1.1\r\nHost: " + target.host() + "\r\n";
        if (!policy.userAgent.empty()) head += "User-Agent: " + policy.userAgent + "\r\n";
        bool cacheControl = false;
        for (const auto& [name, value] : request.headers) {
            // These are the browser's to set; a line break would start another header
            const std::string key = lower(name);
            if (key == "cache-control") cacheControl = true;
            if (key == "host" || key == "cookie" || key == "origin" || key == "connection" ||
                key == "accept-encoding" || key == "content-length" || key == "transfer-encoding") continue;
            if (name.find_first_of("\r\n:") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) continue;
            head += name + ": " + value + "\r\n";
        }
        // The body is passed on as it comes, so it must not be compressed
        head += "Accept-Encoding: identity\r\n";
        // The request's cache mode is no-store: no cache on the way may answer
        // it (Fetch, HTTP-network-or-cache fetch). Added here, below CORS, it
        // asks for no preflight.
        if (!cacheControl) head += "Cache-Control: no-cache\r\n";
        if (cors) head += "Origin: " + requestOrigin + "\r\n";
        if (withCredentials) {
            Zepra::Networking::CookieContext context;
            context.initiator = pageUrl;
            const std::string cookies = Zepra::Networking::getCookieManager().getCookiesForUrl(url, context);
            if (!cookies.empty()) head += "Cookie: " + cookies + "\r\n";
        }
        head += "\r\n";
        if (!wire.writeAll(head.data(), head.size())) return fail("Could not send the request to " + target.host());

        // ---- Response head ----
        decoder = HttpStreamDecoder();
        body.clear();
        char buffer[16 * 1024];
        const auto headDeadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs * 2);
        while (decoder.state() == HttpStreamDecoder::State::Head) {
            if (cancelled()) return;
            if (Clock::now() > headDeadline) return fail("No response from " + target.host());
            const int n = wire.read(buffer, sizeof(buffer), kAbortPollMs);
            if (n == 0) continue;
            if (n < 0) {
                decoder.connectionClosed();
                break;
            }
            decoder.feed(buffer, static_cast<size_t>(n), body);
        }
        if (decoder.state() == HttpStreamDecoder::State::Failed) return fail("No valid response from " + target.host());

        if (target.protocol == "https:") {
            for (const std::string& value : decoder.headerValues("strict-transport-security")) {
                Zepra::Networking::getHstsStore().noteHeader(host, value, static_cast<int64_t>(std::time(nullptr)));
            }
        }
        if (withCredentials) {
            Zepra::Networking::CookieContext context;
            context.initiator = pageUrl;
            for (const std::string& value : decoder.headerValues("set-cookie")) {
                Zepra::Networking::getCookieManager().setCookie(value, url, context);
            }
        }

        if (isRedirect(decoder.status())) {
            const std::vector<std::string> location = decoder.headerValues("location");
            if (!location.empty()) {
                const PageUrl next = PageUrl::resolve(url, location.front());
                if (!next.valid) return fail("Redirect to an invalid URL from " + url);
                const bool nextCrossOrigin = next.origin() != pageOrigin || pageOrigin == "null";
                if (nextCrossOrigin && (!next.username.empty() || !next.password.empty())) {
                    return fail("Redirect to a URL with credentials from " + url);
                }
                if (crossOrigin && next.origin() != target.origin()) tainted = true;
                url = next.withoutFragment();
                continue;
            }
        }

        if (cors) {
            if (!eventStreamCorsAllows(decoder.headerValues("access-control-allow-origin"),
                                       decoder.headerValues("access-control-allow-credentials"),
                                       requestOrigin, request.credentials == "include")) {
                return fail("CORS: " + url + " does not allow " + requestOrigin);
            }
        }
        for (const std::string& value : decoder.headerValues("content-encoding")) {
            if (!value.empty() && lower(trim(value)) != "identity") return fail("Compressed response from " + url);
        }
        break;
    }

    // ---- Announce, then pass the body on ----
    if (cancelled()) return;
    FetchResponse response;
    response.status = decoder.status();
    response.statusText = decoder.statusText();
    response.url = url;
    response.headers = decoder.headers();
    if (callbacks.opened) callbacks.opened(std::move(response));
    // Only a 200 response's body is an event stream; any other is dropped with the connection
    if (decoder.status() == 200) {
        char buffer[16 * 1024];
        for (;;) {
            if (cancelled()) return;
            if (!body.empty() && callbacks.data) callbacks.data(std::move(body));
            body.clear();
            if (decoder.state() != HttpStreamDecoder::State::Body) break;
            const int n = wire.read(buffer, sizeof(buffer), kAbortPollMs);
            if (n == 0) continue;
            if (n < 0) {
                decoder.connectionClosed();
                break;
            }
            decoder.feed(buffer, static_cast<size_t>(n), body);
        }
    }
    wire.shut();
    if (cancelled() || !callbacks.closed) return;
    callbacks.closed(decoder.state() == HttpStreamDecoder::State::Failed ? std::string("The response was cut off")
                                                                         : std::string());
}

} // namespace

// ---------------------------------------------------------------------------
// HttpStreamDecoder
// ---------------------------------------------------------------------------

std::vector<std::string> HttpStreamDecoder::headerValues(const std::string& name) const {
    std::vector<std::string> values;
    const std::string wanted = lower(name);
    for (const auto& [key, value] : headers_) {
        if (lower(key) == wanted) values.push_back(value);
    }
    return values;
}

// The status line and headers in `head` (its lines end with LF, CR optional).
// False when it is not an HTTP response.
bool HttpStreamDecoder::parseHead(const std::string& head) {
    status_ = 0;
    statusText_.clear();
    headers_.clear();
    size_t start = 0;
    bool first = true;
    while (start < head.size()) {
        size_t end = head.find('\n', start);
        if (end == std::string::npos) end = head.size();
        std::string line = head.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) {
            first = false;
            // HTTP/1.x SP status SP reason
            if (line.compare(0, 7, "HTTP/1.") != 0) return false;
            const size_t space = line.find(' ');
            if (space == std::string::npos || line.size() < space + 4) return false;
            int status = 0;
            for (size_t i = space + 1; i < space + 4; i++) {
                if (line[i] < '0' || line[i] > '9') return false;
                status = status * 10 + (line[i] - '0');
            }
            if (line.size() > space + 4 && line[space + 4] != ' ') return false;
            status_ = status;
            statusText_ = line.size() > space + 5 ? line.substr(space + 5) : std::string();
            continue;
        }
        if (line.empty()) break;
        const size_t colon = line.find(':');
        // A line without a name, or one folded onto the line before, is skipped
        if (colon == std::string::npos || colon == 0 || line[0] == ' ' || line[0] == '\t') continue;
        headers_.emplace_back(line.substr(0, colon), trim(line.substr(colon + 1)));
    }
    return status_ >= 100;
}

void HttpStreamDecoder::feed(const char* bytes, size_t length, std::string& body) {
    size_t i = 0;
    while (i < length) {
        switch (state_) {
            case State::Head: {
                // The head ends with an empty line
                bool complete = false;
                while (i < length && !complete) {
                    const char c = bytes[i++];
                    head_.push_back(c);
                    if (c != '\n') continue;
                    const size_t n = head_.size();
                    complete = (n >= 2 && head_[n - 2] == '\n') ||
                               (n >= 3 && head_[n - 2] == '\r' && head_[n - 3] == '\n');
                }
                if (!complete) {
                    if (head_.size() > kMaxHeadBytes) state_ = State::Failed;
                    break;
                }
                std::string head;
                head.swap(head_);
                if (!parseHead(head)) {
                    state_ = State::Failed;
                    break;
                }
                // An interim response: the real one follows
                if (status_ >= 100 && status_ < 200 && status_ != 101) break;
                remaining_ = 0;
                framing_ = Framing::UntilClose;
                bool chunked = false;
                for (const std::string& value : headerValues("transfer-encoding")) {
                    if (hasToken(value, "chunked")) chunked = true;
                }
                if (status_ == 204 || status_ == 304 || status_ == 101) {
                    framing_ = Framing::Length;
                } else if (chunked) {
                    framing_ = Framing::Chunked;
                    chunk_ = Chunk::Size;
                    line_.clear();
                } else {
                    const std::vector<std::string> lengths = headerValues("content-length");
                    if (!lengths.empty()) {
                        const std::string& text = lengths.front();
                        uint64_t value = 0;
                        bool valid = !text.empty() && text.size() <= 18;
                        for (char c : text) {
                            if (c < '0' || c > '9') valid = false;
                            else value = value * 10 + static_cast<uint64_t>(c - '0');
                        }
                        if (!valid) {
                            state_ = State::Failed;
                            break;
                        }
                        framing_ = Framing::Length;
                        remaining_ = value;
                    }
                }
                state_ = framing_ == Framing::Length && remaining_ == 0 ? State::Done : State::Body;
                break;
            }
            case State::Body:
                if (framing_ == Framing::UntilClose) {
                    body.append(bytes + i, length - i);
                    i = length;
                } else if (framing_ == Framing::Length) {
                    const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining_, length - i));
                    body.append(bytes + i, take);
                    i += take;
                    remaining_ -= take;
                    if (remaining_ == 0) state_ = State::Done;
                } else {
                    feedChunked(bytes + i, length - i, body);
                    i = length;
                }
                break;
            case State::Done:
            case State::Failed:
                return;   // what follows the response is not part of it
        }
    }
}

// Chunked transfer coding (RFC 9112 section 7.1)
void HttpStreamDecoder::feedChunked(const char* bytes, size_t length, std::string& body) {
    size_t i = 0;
    while (i < length && state_ == State::Body) {
        switch (chunk_) {
            case Chunk::Size: {
                const char c = bytes[i++];
                if (c != '\n') {
                    line_.push_back(c);
                    if (line_.size() > 1024) state_ = State::Failed;
                    break;
                }
                // Hex digits, then optional extensions after ';'
                std::string digits = trim(line_.substr(0, line_.find(';')));
                line_.clear();
                uint64_t size = 0;
                bool valid = !digits.empty() && digits.size() <= 15;
                for (char d : digits) {
                    int v = -1;
                    if (d >= '0' && d <= '9') v = d - '0';
                    else if (d >= 'a' && d <= 'f') v = d - 'a' + 10;
                    else if (d >= 'A' && d <= 'F') v = d - 'A' + 10;
                    if (v < 0) valid = false;
                    else size = size * 16 + static_cast<uint64_t>(v);
                }
                if (!valid) {
                    state_ = State::Failed;
                    break;
                }
                remaining_ = size;
                chunk_ = size == 0 ? Chunk::Trailers : Chunk::Data;
                break;
            }
            case Chunk::Data: {
                const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining_, length - i));
                body.append(bytes + i, take);
                i += take;
                remaining_ -= take;
                if (remaining_ == 0) chunk_ = Chunk::DataEnd;
                break;
            }
            case Chunk::DataEnd:
                // The line end after the chunk's data
                if (bytes[i++] == '\n') chunk_ = Chunk::Size;
                break;
            case Chunk::Trailers: {
                const char c = bytes[i++];
                if (c != '\n') {
                    line_.push_back(c);
                    if (line_.size() > kMaxHeadBytes) state_ = State::Failed;
                    break;
                }
                // Trailer fields are dropped; an empty line ends the body
                const bool empty = line_.empty() || line_ == "\r";
                line_.clear();
                if (empty) state_ = State::Done;
                break;
            }
        }
    }
}

void HttpStreamDecoder::connectionClosed() {
    if (state_ == State::Head) {
        state_ = State::Failed;
    } else if (state_ == State::Body) {
        state_ = framing_ == Framing::UntilClose ? State::Done : State::Failed;
    }
}

// ---------------------------------------------------------------------------

bool eventStreamCorsAllows(const std::vector<std::string>& allowOrigin,
                           const std::vector<std::string>& allowCredentials,
                           const std::string& requestOrigin, bool withCredentials) {
    // Several values never match one origin
    if (allowOrigin.size() != 1) return false;
    const std::string& origin = allowOrigin.front();
    if (!withCredentials && origin == "*") return true;
    if (origin != requestOrigin) return false;
    if (!withCredentials) return true;
    return allowCredentials.size() == 1 && allowCredentials.front() == "true";
}

EventStreamHandler networkEventStreamHandler(EventStreamPolicy policy) {
    return [policy = std::move(policy)](const FetchRequest& request, EventStreamCallbacks callbacks) {
        ignoreSigpipe();
        // No response: the page tries again after its reconnection time
        const auto refuse = [&callbacks](const char* why) {
            if (!callbacks.opened) return;
            FetchResponse none;
            none.error = why;
            callbacks.opened(std::move(none));
        };
        if (g_liveStreams.fetch_add(1) >= kMaxStreams) {
            g_liveStreams.fetch_sub(1);
            return refuse("Too many event streams are open");
        }
        // The thread ends with the stream: when the server closes it, the
        // connection breaks, or `request.aborted` is set
        try {
            std::thread([request, callbacks, policy] {
                try {
                    runStream(request, callbacks, policy);
                } catch (...) {
                    // Out of memory or a failure below: the stream is over
                    const bool wanted = !(request.aborted && request.aborted->load());
                    try {
                        if (wanted && callbacks.closed) callbacks.closed("The event stream failed");
                    } catch (...) {
                    }
                }
                g_liveStreams.fetch_sub(1);
            }).detach();
        } catch (const std::system_error&) {
            g_liveStreams.fetch_sub(1);
            refuse("Could not start a thread for the event stream");
        }
    };
}

} // namespace Zepra::WebCore
