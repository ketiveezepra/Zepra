// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file eventsource_parser.cpp
 * @brief The text/event-stream parser. See eventsource_parser.hpp
 */

#include "scripting/eventsource_parser.hpp"

#include <limits>
#include <utility>

namespace Zepra::WebCore {

namespace {

const char kBom[] = "\xEF\xBB\xBF";
const char kReplacement[] = "\xEF\xBF\xBD";   // U+FFFD

} // namespace

EventStreamParser::EventStreamParser(std::string lastEventId)
    : idBuffer_(lastEventId), lastEventId_(std::move(lastEventId)) {}

std::string EventStreamParser::decodeUtf8(const std::string& bytes) {
    std::string out;
    out.reserve(bytes.size());
    const size_t n = bytes.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char lead = static_cast<unsigned char>(bytes[i]);
        if (lead < 0x80) {
            out.push_back(static_cast<char>(lead));
            i++;
            continue;
        }
        // How many continuation bytes follow this lead, and the range the
        // first of them must be in (which rules out overlong forms,
        // surrogates and code points past U+10FFFF)
        size_t needed = 0;
        unsigned char lower = 0x80, upper = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            needed = 1;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            needed = 2;
            if (lead == 0xE0) lower = 0xA0;
            if (lead == 0xED) upper = 0x9F;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            needed = 3;
            if (lead == 0xF0) lower = 0x90;
            if (lead == 0xF4) upper = 0x8F;
        } else {
            out += kReplacement;
            i++;
            continue;
        }
        // The sequence ends at the first byte that cannot continue it; that
        // byte is decoded again on its own
        size_t seen = 0;
        while (seen < needed && i + 1 + seen < n) {
            const unsigned char c = static_cast<unsigned char>(bytes[i + 1 + seen]);
            if (c < lower || c > upper) break;
            lower = 0x80;
            upper = 0xBF;
            seen++;
        }
        if (seen == needed) {
            out.append(bytes, i, needed + 1);
        } else {
            out += kReplacement;
        }
        i += seen + 1;
    }
    return out;
}

void EventStreamParser::feed(const char* bytes, size_t length, std::vector<Event>& out) {
    size_t i = 0;
    if (!started_) {
        // One leading U+FEFF is not part of the stream
        while (i < length && start_.size() < 3) {
            start_.push_back(bytes[i++]);
            if (start_.compare(0, start_.size(), kBom, start_.size()) != 0) break;
        }
        const bool prefixOfBom = start_.compare(0, start_.size(), kBom, start_.size()) == 0;
        if (prefixOfBom && start_.size() < 3) return;   // not decided yet
        started_ = true;
        std::string held;
        if (!prefixOfBom) held.swap(start_);
        start_.clear();
        if (!held.empty()) feed(held.data(), held.size(), out);
    }
    for (; i < length; i++) {
        const char c = bytes[i];
        if (skipLineFeed_) {
            skipLineFeed_ = false;
            if (c == '\n') continue;
        }
        if (c == '\r') {
            skipLineFeed_ = true;
            processLine(out);
        } else if (c == '\n') {
            processLine(out);
        } else {
            line_.push_back(c);
        }
    }
}

void EventStreamParser::processLine(std::vector<Event>& out) {
    std::string raw;
    raw.swap(line_);
    if (raw.empty()) {
        dispatch(out);
        return;
    }
    if (raw[0] == ':') return;   // a comment
    const std::string line = decodeUtf8(raw);
    const size_t colon = line.find(':');
    if (colon == std::string::npos) {
        processField(line, std::string());
        return;
    }
    // One space after the colon is not part of the value
    size_t valueStart = colon + 1;
    if (valueStart < line.size() && line[valueStart] == ' ') valueStart++;
    processField(line.substr(0, colon), line.substr(valueStart));
}

void EventStreamParser::processField(const std::string& name, const std::string& value) {
    if (name == "event") {
        eventType_ = value;
    } else if (name == "data") {
        data_ += value;
        data_.push_back('\n');
    } else if (name == "id") {
        if (value.find('\0') == std::string::npos) idBuffer_ = value;
    } else if (name == "retry") {
        if (value.empty()) return;
        uint64_t ms = 0;
        const uint64_t max = std::numeric_limits<uint64_t>::max();
        for (char c : value) {
            if (c < '0' || c > '9') return;
            const uint64_t digit = static_cast<uint64_t>(c - '0');
            ms = ms > (max - digit) / 10 ? max : ms * 10 + digit;
        }
        retryMs_ = ms;
    }
    // Any other field is ignored
}

void EventStreamParser::dispatch(std::vector<Event>& out) {
    lastEventId_ = idBuffer_;
    if (data_.empty()) {
        eventType_.clear();
        return;
    }
    data_.pop_back();   // the LF after the last data line
    Event event;
    event.type = eventType_.empty() ? std::string("message") : eventType_;
    event.data.swap(data_);
    event.lastEventId = lastEventId_;
    data_.clear();
    eventType_.clear();
    out.push_back(std::move(event));
}

} // namespace Zepra::WebCore
