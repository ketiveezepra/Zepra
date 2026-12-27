// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_parser.hpp
 * @brief The text/event-stream parser (HTML "Server-sent events", sections
 *        "Parsing an event stream" and "Interpreting an event stream")
 *
 * Bytes go in as they arrive, in pieces of any size; complete events come
 * out. The stream is UTF-8 (malformed sequences become U+FFFD), one leading
 * byte order mark is dropped, and a line ends with CRLF, LF or CR. It knows
 * nothing of the network or of script.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Zepra::WebCore {

class EventStreamParser {
public:
    /// One event to dispatch at the EventSource
    struct Event {
        std::string type;          ///< "message" unless the stream named it
        std::string data;          ///< the data lines joined with LF
        std::string lastEventId;   ///< the last event ID string at dispatch
    };

    /// `lastEventId` is the EventSource's last event ID string so far: an
    /// event without an `id` field of its own keeps reporting it after a
    /// reconnection, as browsers do
    explicit EventStreamParser(std::string lastEventId = std::string());

    /// Takes the next bytes of the stream and appends the events they complete to `out`
    void feed(const char* bytes, size_t length, std::vector<Event>& out);
    void feed(const std::string& bytes, std::vector<Event>& out) { feed(bytes.data(), bytes.size(), out); }

    /// The last event ID string: the `id` buffer as it was at the last blank
    /// line (also one that dispatched nothing). Sent as Last-Event-ID.
    const std::string& lastEventId() const { return lastEventId_; }

    /// The reconnection time (ms) the stream asked for with `retry`, once it did
    const std::optional<uint64_t>& retryMs() const { return retryMs_; }

    /// The text of `bytes` as the UTF-8 decoder gives it: each malformed
    /// sequence becomes U+FFFD (Encoding Standard, "UTF-8 decoder")
    static std::string decodeUtf8(const std::string& bytes);

private:
    void processLine(std::vector<Event>& out);
    void processField(const std::string& name, const std::string& value);
    void dispatch(std::vector<Event>& out);

    std::string line_;             // the bytes of the line being read
    bool skipLineFeed_ = false;    // the last byte was CR: an LF right after it belongs to it
    // The first bytes of the stream, held back until they are known to be a
    // byte order mark or not
    std::string start_;
    bool started_ = false;

    std::string data_;             // data buffer
    std::string eventType_;        // event type buffer
    std::string idBuffer_;         // last event ID buffer
    std::string lastEventId_;      // last event ID string
    std::optional<uint64_t> retryMs_;
};

} // namespace Zepra::WebCore
