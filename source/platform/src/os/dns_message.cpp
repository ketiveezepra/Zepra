// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "zepra/os/dns_message.h"

namespace zepra::os::dns {

namespace {

char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool validLabelChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '_';
}

uint16_t read16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t read32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

/// Reads the name at *pos into out (lower case, dotted, no trailing dot) and
/// moves *pos past it. Compression pointers must point before the place they
/// are read from, so a loop is impossible; at most 16 are followed anyway.
bool readName(const uint8_t* data, size_t size, size_t* pos, std::string& out) {
    out.clear();
    size_t p = *pos;
    size_t end = 0;  // where the name ends in the packet, set at the first pointer
    bool jumped = false;
    int jumps = 0;
    for (;;) {
        if (p >= size) return false;
        uint8_t len = data[p];
        if ((len & 0xC0) == 0xC0) {
            if (p + 1 >= size) return false;
            size_t target = static_cast<size_t>(((len & 0x3F) << 8) | data[p + 1]);
            if (target >= p || ++jumps > 16) return false;
            if (!jumped) end = p + 2;
            jumped = true;
            p = target;
            continue;
        }
        if ((len & 0xC0) != 0) return false;  // 0x40/0x80: reserved label types
        if (len == 0) {
            p += 1;
            break;
        }
        if (p + 1 + len > size) return false;
        if (!out.empty()) out += '.';
        for (size_t i = 0; i < len; i++) out += lower(static_cast<char>(data[p + 1 + i]));
        if (out.size() > 253) return false;
        p += 1 + len;
    }
    *pos = jumped ? end : p;
    return true;
}

std::string normalise(const std::string& host) {
    std::string h;
    h.reserve(host.size());
    for (char c : host) h += lower(c);
    if (!h.empty() && h.back() == '.') h.pop_back();
    return h;
}

} // namespace

bool buildQuery(const std::string& host, uint16_t id, std::vector<uint8_t>& out) {
    std::string name = normalise(host);
    if (name.empty() || name.size() > 253) return false;
    out.clear();
    const uint8_t header[12] = {
        static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF),
        0x01, 0x00,  // standard query, recursion desired
        0x00, 0x01,  // one question
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    out.insert(out.end(), header, header + 12);
    size_t start = 0;
    while (start <= name.size()) {
        size_t dot = name.find('.', start);
        if (dot == std::string::npos) dot = name.size();
        size_t len = dot - start;
        if (len == 0 || len > 63) return false;
        out.push_back(static_cast<uint8_t>(len));
        for (size_t i = start; i < dot; i++) {
            if (!validLabelChar(name[i])) return false;
            out.push_back(static_cast<uint8_t>(name[i]));
        }
        start = dot + 1;
    }
    out.push_back(0);
    out.push_back(0); out.push_back(kTypeA);
    out.push_back(0); out.push_back(kClassIN);
    return true;
}

bool parseResponse(const uint8_t* data, size_t size, uint16_t id, const std::string& host,
                   Answer& out) {
    out = Answer{};
    if (!data || size < 12) return false;
    out.id = read16(data);
    if (out.id != id) return false;
    uint16_t flags = read16(data + 2);
    if (!(flags & 0x8000)) return false;          // not a response
    if (((flags >> 11) & 0xF) != 0) return false; // not a standard query
    out.truncated = (flags & 0x0200) != 0;
    out.rcode = static_cast<uint8_t>(flags & 0xF);
    uint16_t qd = read16(data + 4), an = read16(data + 6);
    if (qd != 1) return false;

    size_t pos = 12;
    std::string qname;
    if (!readName(data, size, &pos, qname)) return false;
    if (pos + 4 > size) return false;
    if (qname != normalise(host)) return false;
    if (read16(data + pos) != kTypeA || read16(data + pos + 2) != kClassIN) return false;
    pos += 4;
    if (out.rcode != 0) return true;

    // Follow the CNAME chain from the question's name: only records for a
    // name in the chain count, so an answer cannot slip in other names
    std::vector<std::string> names{qname};
    for (uint16_t i = 0; i < an; i++) {
        std::string rname;
        if (!readName(data, size, &pos, rname)) return false;
        if (pos + 10 > size) return false;
        uint16_t type = read16(data + pos);
        uint16_t cls = read16(data + pos + 2);
        uint32_t ttl = read32(data + pos + 4);
        uint16_t rdlen = read16(data + pos + 8);
        pos += 10;
        if (pos + rdlen > size) return false;
        bool ours = false;
        for (const auto& n : names) ours = ours || n == rname;
        if (ours && cls == kClassIN) {
            if (type == kTypeA) {
                if (rdlen != 4) return false;
                out.addresses.push_back({data[pos], data[pos + 1], data[pos + 2], data[pos + 3]});
                out.ttls.push_back(ttl);
            } else if (type == kTypeCNAME) {
                size_t p = pos;
                std::string target;
                if (!readName(data, size, &p, target) || p > pos + rdlen) return false;
                if (names.size() < 8) names.push_back(target);
            }
        }
        pos += rdlen;
    }
    return true;
}

} // namespace zepra::os::dns
