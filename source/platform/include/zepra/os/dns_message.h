// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// DNS over UDP, packet side only (RFC 1035): builds an A-record query and
// reads the answer. Used where the system has no resolver of its own
// (NeolyxOS); pure functions, so it is tested on every system.
//
// The parser treats every packet as hostile: every length and offset is
// checked, compression pointers may only point backwards and at most 16 are
// followed per name, and nothing is read past the end of the packet.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace zepra::os::dns {

constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypeCNAME = 5;
constexpr uint16_t kClassIN = 1;
constexpr size_t kMaxUdpPayload = 512;

/// Query for the A records of host (recursion desired). False when host is
/// not a valid name (empty label, label over 63 bytes, name over 253 bytes,
/// characters other than letters, digits, '-' and '_').
bool buildQuery(const std::string& host, uint16_t id, std::vector<uint8_t>& out);

struct Answer {
    uint16_t id = 0;
    uint8_t rcode = 0;          // 0 no error, 3 no such name
    bool truncated = false;
    std::vector<uint32_t> ttls;
    std::vector<std::array<uint8_t, 4>> addresses;  // A records, in order
};

/// Reads a response to a query for host with this id. False when the packet
/// is malformed, is not a response, has another id, or asks another question.
/// A response with rcode != 0 parses (true) with no addresses.
bool parseResponse(const uint8_t* data, size_t size, uint16_t id, const std::string& host,
                   Answer& out);

} // namespace zepra::os::dns
