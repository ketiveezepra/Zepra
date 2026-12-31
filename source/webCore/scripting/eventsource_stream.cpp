// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_stream.cpp
 * @brief The wire under EventSource. See eventsource_stream.hpp
 */

#include "scripting/eventsource_stream.hpp"
#include "scripting/live_wire.hpp"
#include "scripting/page_url.hpp"

#include "dns_resolver.hpp"
#include "hsts_store.hpp"

#include "zepra/os/net.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <memory>

namespace Zepra::WebCore {

namespace {

namespace os = ::zepra::os;

using Clock = std::chrono::steady_clock;

constexpr int kConnectTimeoutMs = 30000;
constexpr int kWriteTimeoutMs = 30000;
constexpr int kAbortPollMs = 250;         // how often a quiet stream looks whether it is still wanted
constexpr size_t kMaxHeadBytes = 256 * 1024;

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

/// A connected socket to `address`, or os::kNoSocket. `cancelled` saying so stops the attempt.
os::Socket connectAddress(const std::string& address, int port, Clock::time_point deadline,
                          const std::function<bool()>& cancelled) {
    bool pending = false;
    const os::Socket socket = os::tcpConnectBegin(address, static_cast<uint16_t>(port), pending);
    if (socket < 0) return os::kNoSocket;
    bool answered = !pending;
    while (!answered && !cancelled()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) break;
        const int ready = os::waitSocket(socket, true, nullptr, static_cast<int>(std::min<long long>(left, kAbortPollMs)));
        if (ready < 0) break;
        if (ready & os::kWaitWritable) answered = true;
    }
    if (!answered || !os::tcpConnectEnd(socket)) {
        os::close(socket);
        return os::kNoSocket;
    }
    return socket;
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

class NetworkEventStreamWire final : public EventStreamWire {
public:
    explicit NetworkEventStreamWire(std::function<bool()> cancelled) : cancelled_(std::move(cancelled)) {
        os::netStartup();
    }

    Answer get(const Request& request) override;
    Read read(std::string& body) override;

private:
    bool connect(const PageUrl& target, std::string& error);
    bool waitForPeer(bool forWrite, Clock::time_point deadline) const;
    int readSome(char* buffer, size_t size);

    std::function<bool()> cancelled_;
    LiveWire wire_;
    HttpStreamDecoder decoder_;
    std::string early_;   // body bytes that arrived with the head
};

/// Until the server takes or sends more; false once the stream is not wanted or the time is over
bool NetworkEventStreamWire::waitForPeer(bool forWrite, Clock::time_point deadline) const {
    while (!cancelled_()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) return false;
        const int ready = os::waitSocket(wire_.socket, forWrite, nullptr, static_cast<int>(std::min<long long>(left, kAbortPollMs)));
        if (ready != 0) return ready > 0;
    }
    return false;
}

/// Bytes read; 0 when nothing came for a while; -1 when the server closed or the read failed
int NetworkEventStreamWire::readSome(char* buffer, size_t size) {
    if (!wire_.hasBuffered()) {
        const int ready = os::waitSocket(wire_.socket, wire_.readNeedsWrite, nullptr, kAbortPollMs);
        if (ready <= 0) return ready;
    }
    return wire_.read(buffer, size);
}

bool NetworkEventStreamWire::connect(const PageUrl& target, std::string& error) {
    const int port = portOf(target);
    if (port <= 0 || !isHeaderSafeHost(target.hostname)) {
        error = "Invalid host or port in the URL";
        return false;
    }
    std::string host = target.hostname;
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    std::vector<std::string> addresses;
    if (os::isIpLiteral(host)) {
        addresses.push_back(host);
    } else {
        const Zepra::Networking::DnsResult found = Zepra::Networking::getDnsResolver().resolve(host);
        if (found.success) addresses = found.addresses;
    }
    if (addresses.empty()) {
        error = "Could not resolve " + host;
        return false;
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
    for (const std::string& address : addresses) {
        if (cancelled_()) break;
        if (const os::Socket made = connectAddress(address, port, deadline, cancelled_); made >= 0) {
            wire_.take(made);
            break;
        }
    }
    if (wire_.socket < 0) {
        error = "Could not connect to " + target.host();
        return false;
    }
    if (target.protocol == "https:" &&
        !wire_.startTls(host, port, [&](bool forWrite) { return waitForPeer(forWrite, deadline); })) {
        error = "TLS handshake with " + target.host() + " failed";
        return false;
    }
    return true;
}

EventStreamWire::Answer NetworkEventStreamWire::get(const Request& request) {
    wire_.shut();
    decoder_ = HttpStreamDecoder();
    early_.clear();
    Answer answer;
    const auto failed = [&](const std::string& why) {
        wire_.shut();
        answer = Answer();
        answer.error = cancelled_() ? std::string("Not wanted any more") : why;
        return answer;
    };

    const PageUrl target = PageUrl::parse(request.url);
    if (!target.valid || (target.protocol != "http:" && target.protocol != "https:") || target.hostname.empty())
        return failed("Not an HTTP(S) URL");
    std::string why;
    if (!connect(target, why)) return failed(why);

    // ---- Request ----
    std::string resource = target.pathname.empty() ? std::string("/") : target.pathname;
    if (target.hasQuery) resource += "?" + target.query;
    std::string head = "GET " + encodeTarget(resource) + " HTTP/1.1\r\nHost: " + target.host() + "\r\n";
    const auto add = [&head](const std::string& name, const std::string& value) {
        // A line break would start another header
        if (value.empty() || name.find_first_of("\r\n:") != std::string::npos ||
            value.find_first_of(std::string("\r\n\0", 3)) != std::string::npos) return;
        head += name + ": " + value + "\r\n";
    };
    add("User-Agent", request.userAgent);
    for (const auto& [name, value] : request.headers) {
        const std::string key = lower(name);
        if (key == "host" || key == "cookie" || key == "connection" || key == "accept-encoding" ||
            key == "content-length" || key == "transfer-encoding") continue;
        add(name, value);
    }
    // The body is passed on as it comes, so it must not be compressed
    add("Accept-Encoding", "identity");
    add("Cookie", request.cookies);
    head += "\r\n";
    const auto writeDeadline = Clock::now() + std::chrono::milliseconds(kWriteTimeoutMs);
    if (!wire_.writeAll(head.data(), head.size(), [&](bool forWrite) { return waitForPeer(forWrite, writeDeadline); }))
        return failed("Could not send the request to " + target.host());

    // ---- Response head ----
    char buffer[16 * 1024];
    const auto deadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs * 2);
    while (decoder_.state() == HttpStreamDecoder::State::Head) {
        if (cancelled_() || Clock::now() > deadline) return failed("No response from " + target.host());
        const int n = readSome(buffer, sizeof(buffer));
        if (n == 0) continue;
        if (n < 0) {
            decoder_.connectionClosed();
            break;
        }
        decoder_.feed(buffer, static_cast<size_t>(n), early_);
    }
    if (decoder_.state() == HttpStreamDecoder::State::Failed) return failed("No valid response from " + target.host());

    if (target.protocol == "https:") {
        for (const std::string& value : decoder_.headerValues("strict-transport-security")) {
            Zepra::Networking::getHstsStore().noteHeader(target.hostname, value, static_cast<int64_t>(std::time(nullptr)));
        }
    }
    if (decoder_.status() == 200) {
        for (const std::string& value : decoder_.headerValues("content-encoding")) {
            if (!value.empty() && lower(trim(value)) != "identity") return failed("Compressed response from " + target.host());
        }
    }
    answer.status = decoder_.status();
    answer.statusText = decoder_.statusText();
    answer.headers = decoder_.headers();
    return answer;
}

EventStreamWire::Read NetworkEventStreamWire::read(std::string& body) {
    if (cancelled_()) return Read::Broken;
    if (!early_.empty()) {
        body += early_;
        early_.clear();
        return Read::Data;
    }
    if (decoder_.state() == HttpStreamDecoder::State::Body) {
        char buffer[16 * 1024];
        const int n = readSome(buffer, sizeof(buffer));
        if (n == 0) return Read::Nothing;
        const size_t before = body.size();
        if (n < 0) decoder_.connectionClosed();
        else decoder_.feed(buffer, static_cast<size_t>(n), body);
        if (body.size() > before) return Read::Data;
        if (decoder_.state() == HttpStreamDecoder::State::Body) return Read::Nothing;
    }
    return decoder_.state() == HttpStreamDecoder::State::Done ? Read::Ended : Read::Broken;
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

std::unique_ptr<EventStreamWire> networkEventStreamWire(std::function<bool()> cancelled) {
    return std::make_unique<NetworkEventStreamWire>(std::move(cancelled));
}

} // namespace Zepra::WebCore
