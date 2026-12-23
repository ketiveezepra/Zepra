// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// TCP client sockets and name lookup: the part of networking that differs by
// system. NeolyxOS has IPv4 TCP sockets whose recv never blocks, no poll and
// no DNS syscall: waitReadable() polls, and resolve() asks the interfaces'
// DNS servers itself with the packets from dns_message.h.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace zepra::os {

struct Ipv4 {
    uint8_t b[4] = {0, 0, 0, 0};
};

using Socket = long;  // < 0: none
constexpr Socket kNoSocket = -1;

/// timeoutMs < 0: the system's own limit. kNoSocket on failure, with a
/// reason in *error when error is not null.
Socket tcpConnect(const Ipv4& addr, uint16_t port, int timeoutMs, std::string* error);
/// Bytes sent, or < 0 on error
long send(Socket s, const void* data, size_t size);
/// Bytes read; 0 when the peer closed; -1 error; -2 nothing to read yet
long recv(Socket s, void* data, size_t size);
void close(Socket s);
/// 1 when s has data or was closed by the peer, 0 on timeout, -1 on error.
/// NeolyxOS cannot peek: it returns 1 when the socket is still open and lets
/// the caller's recv() say -2.
int waitReadable(Socket s, int timeoutMs);

/// IPv4 addresses for host (a dotted quad is returned as is)
bool resolve(const std::string& host, std::vector<Ipv4>& out, int timeoutMs);
/// The DNS servers the system was configured with (may be empty)
std::vector<Ipv4> dnsServers();

bool parseIpv4(const std::string& text, Ipv4& out);

} // namespace zepra::os
