// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// TCP client sockets and name lookup: the part of networking that differs by
// system. NeolyxOS has IPv4 TCP sockets whose recv never blocks, no poll and
// no DNS syscall: waitReadable() polls, and resolve() asks the interfaces'
// DNS servers itself with the packets from dns_message.h.
//
// The second half (netStartup() and below) is what a long-lived connection
// with its own thread needs: WebSocket and EventSource in webCore. Linux and
// macOS use BSD sockets, poll() and a pipe, Windows Winsock, select() and a
// loopback socket pair (src/os/net_sockets.inc for both); NeolyxOS polls.

#pragma once

#include <atomic>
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
/// Bytes sent; < 0 on error, -2 when s does not block (setBlocking) and nothing could be taken now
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

// ---- Connections that live long ----

/// Before a program's first socket; calling it again costs nothing. Starts
/// Winsock on Windows. On Linux and macOS a write to a connection the peer
/// closed then fails instead of ending the process (SIGPIPE is ignored,
/// unless the program installed its own handler).
void netStartup();

/// Whether text is an IPv4 or IPv6 address (NeolyxOS: IPv4 only)
bool isIpLiteral(const std::string& text);

/// Starts a TCP connection to the address in text form (IPv4 or IPv6)
/// without waiting for it. kNoSocket when it failed at once. `pending` says
/// whether it is still under way: then wait with waitSocket(forWrite). Either
/// way tcpConnectEnd() comes next. NeolyxOS connects before it returns.
Socket tcpConnectBegin(const std::string& address, uint16_t port, bool& pending);
/// Whether the connection was made. If so the socket is ready for use:
/// send() blocks, small writes leave at once (TCP_NODELAY). If not, close() it.
bool tcpConnectEnd(Socket s);

/// How long a blocked read or write on s waits before it fails. recv() never
/// blocks, so the read limit matters to code that reads the descriptor
/// itself (TLS). NeolyxOS has none to set.
void setTimeouts(Socket s, int readMs, int writeMs);
/// Whether send(), and code that uses the descriptor itself (TLS), waits when
/// the socket is not ready. After tcpConnectEnd() it does. NeolyxOS: always.
void setBlocking(Socket s, bool on);
/// Ends both directions; close() still has to follow
void shutdown(Socket s);

/// Lets another thread end a waitSocket() early. wake() is safe from any
/// thread; one object serves one waiting thread.
class WakeChannel {
public:
    WakeChannel();
    ~WakeChannel();
    WakeChannel(const WakeChannel&) = delete;
    WakeChannel& operator=(const WakeChannel&) = delete;

    /// False when the system gave no channel: wake() then does nothing
    /// and the waiting thread has to look for its work on a timer
    bool valid() const { return valid_; }
    void wake();

private:
    friend int waitSocket(Socket, bool, WakeChannel*, int);
    bool valid_ = false;
    Socket read_ = kNoSocket;    // a pipe's ends (Windows: two connected sockets)
    Socket write_ = kNoSocket;
    std::atomic<bool> raised_{false};   // NeolyxOS, which has no pipe
};

constexpr int kWaitReadable = 1;   // data, the peer's close or an error: recv() tells which
constexpr int kWaitWritable = 2;   // can be written, or a pending connect ended
constexpr int kWaitWoken = 4;      // wake() was called; that call is used up

/// Waits until s can be read (forWrite: written) or `wake`, which may be
/// null, is woken. A set of kWait bits; 0 when timeoutMs passed or the
/// system cut the wait short (EINTR); -1 on error. timeoutMs < 0: no limit.
/// NeolyxOS cannot ask a socket: it waits one tick and reports s as ready,
/// and the caller's recv() says -2 when nothing came.
int waitSocket(Socket s, bool forWrite, WakeChannel* wake, int timeoutMs);

} // namespace zepra::os
