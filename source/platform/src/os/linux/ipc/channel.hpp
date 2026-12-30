// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file channel.hpp
 * @brief One end of a message pipe between the browser and a page process
 *
 * Rules the browser relies on:
 *  - send(), flush() and receive() never wait for the other side. What the
 *    socket does not take goes to a queue with a fixed limit.
 *  - A page that does not read holds only a few descriptors, in the socket
 *    and in the queue. The kernel counts unread ones for the whole user, so
 *    without a limit one page could use up the share of all others.
 *  - A descriptor from a page is refused. The browser reads without a control
 *    buffer, so the kernel drops such a descriptor before it is ever opened
 *    here, and the channel ends.
 *  - The first malformed packet ends the channel for good.
 *
 * send(), sendWaiting(), flush() and close() may be called from any thread;
 * receive() from one thread only.
 */

#pragma once

#include "message.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace Zepra::Ipc {

struct ChannelOptions {
    Side side = Side::Page;             // which end this is
    Pipe pipe = Pipe::Events;
    LockKind lock = LockKind::Opaque;   // the process's lock; see acceptedTypes()
    size_t mostQueuedMessages = 256;
    size_t mostQueuedBytes = 4 * 1024 * 1024;
    // Descriptors the other side has not read: in the socket, and behind them
    // in the queue. More together than a page has requests open at once.
    size_t mostUnreadDescriptors = 8;
    size_t mostQueuedDescriptors = 16;
};

/// How long to wait before flush() while wantsRetry()
constexpr std::chrono::milliseconds kRetryDelay{10};

enum class SendResult {
    Sent,
    Queued,       // will go out with flush(): see wantsWrite() and wantsRetry()
    QueueFull,    // not taken: the other side does not read; the caller decides what to do
    Refused,      // our own mistake: type, pipe, size or descriptor not allowed here
    Closed,
};

enum class ReceiveResult {
    Message,
    Empty,
    Closed,
    Violation,    // the other side broke the rules: see violation(); end that process
};

class Channel {
public:
    /// Two connected SOCK_SEQPACKET ends, both close-on-exec
    static bool makePair(UniqueFd& first, UniqueFd& second);

    /// Takes a connected AF_UNIX SOCK_SEQPACKET socket; any other descriptor
    /// gives a closed channel. A page makes its channels before the sandbox,
    /// which refuses the calls that check the socket.
    Channel(UniqueFd socket, ChannelOptions options);

    SendResult send(MessageType type, std::span<const uint8_t> payload, int descriptor = -1);

    /// Page side only: waits up to `timeout` for room in the socket. The
    /// browser must never wait for a page, so its end refuses.
    SendResult sendWaiting(MessageType type, std::span<const uint8_t> payload, std::chrono::milliseconds timeout);

    /// Sends what is queued. Sent when nothing is left, Queued otherwise.
    SendResult flush();
    /// Something is queued and POLLOUT tells when to call flush()
    bool wantsWrite() const;
    /// Something is queued that waits for the other side to read descriptors,
    /// or for the kernel. The socket counts as writable meanwhile, so POLLOUT
    /// would spin: call flush() after kRetryDelay instead.
    bool wantsRetry() const;

    ReceiveResult receive(Message& out);
    const std::string& violation() const { return violation_; }

    /// Ends both directions, drops what is queued and wakes every thread that
    /// waits on fd()
    void close();
    bool closed() const { return closed_; }

    /// For poll(): POLLIN to receive, POLLOUT while wantsWrite()
    int fd() const { return socket_.get(); }

private:
    struct Outgoing {
        std::vector<uint8_t> bytes;
        UniqueFd descriptor;
    };
    enum class Step { Done, WaitForRoom, WaitForTime, Broken };

    Step transmit(std::span<const uint8_t> bytes, int descriptor);
    size_t unreadDescriptors();
    SendResult flushLocked();
    SendResult endSending();
    ReceiveResult fail(std::string why);

    UniqueFd socket_;
    const ChannelOptions options_;
    const TypeSet accepted_;
    std::atomic<bool> closed_{false};

    mutable std::mutex sendMutex_;
    std::deque<Outgoing> queue_;
    size_t queuedBytes_ = 0;
    size_t queuedDescriptors_ = 0;
    bool waitsForTime_ = false;               // why the first in the queue was not sent
    uint64_t sentBytes_ = 0;                  // all that the socket took
    std::deque<uint64_t> sentDescriptors_;    // sentBytes_ before each one that may be unread
    uint64_t nextSend_ = kFirstSequence;
    bool sendEnded_ = false;   // messages the peer sent before it went away can still be received

    // Receiving thread only
    std::vector<uint8_t> buffer_;
    uint64_t nextReceive_ = kFirstSequence;
    std::string violation_;
};

} // namespace Zepra::Ipc
