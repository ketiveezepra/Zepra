// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file channel.cpp
 * @brief SOCK_SEQPACKET message channel with bounded, non-blocking sends
 */

#include "channel.hpp"

#include "deadline.hpp"

#include <fcntl.h>
#include <linux/sockios.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace Zepra::Ipc {

namespace {

bool isConnectedSeqpacket(int fd) {
    int type = 0, domain = 0;
    socklen_t size = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) != 0 || type != SOCK_SEQPACKET) return false;
    size = sizeof domain;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size) != 0 || domain != AF_UNIX) return false;
    sockaddr_storage peer{};
    size = sizeof peer;
    return getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size) == 0;
}

} // namespace

bool Channel::makePair(UniqueFd& first, UniqueFd& second) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0) return false;
    first.reset(ends[0]);
    second.reset(ends[1]);
    return true;
}

Channel::Channel(UniqueFd socket, ChannelOptions options)
    : socket_(std::move(socket)), options_(options),
      accepted_(acceptedTypes(options.side, options.pipe, options.lock)), buffer_(kMaxMessageSize) {
    if (!isConnectedSeqpacket(socket_.get())) closed_ = true;
}

void Channel::close() {
    if (closed_.exchange(true)) return;
    // The descriptor stays open until the destructor: another thread may be
    // in poll() on it, and its number must not be reused under that thread
    ::shutdown(socket_.get(), SHUT_RDWR);
    std::lock_guard lock(sendMutex_);   // short: nothing waits while it holds this
    endSending();
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

// How many sent descriptors the other side may not have read yet. Asks the
// kernel, not the other side, which could lie. SIOCOUTQ gives the size of all
// unread packets with the kernel's own overhead, and packets are read in
// order. So a packet is read for certain once less is unread than the bytes
// sent from it on; until then it counts as unread.
size_t Channel::unreadDescriptors() {
    int unread = 0;
    if (sentDescriptors_.empty() || ioctl(socket_.get(), SIOCOUTQ, &unread) != 0) return sentDescriptors_.size();
    while (!sentDescriptors_.empty() && static_cast<uint64_t>(unread) < sentBytes_ - sentDescriptors_.front())
        sentDescriptors_.pop_front();
    return sentDescriptors_.size();
}

Channel::Step Channel::transmit(std::span<const uint8_t> bytes, int descriptor) {
    constexpr int kFlags = MSG_DONTWAIT | MSG_NOSIGNAL;
    if (descriptor >= 0 && unreadDescriptors() >= options_.mostUnreadDescriptors) return Step::WaitForTime;
    for (;;) {
        ssize_t sent = 0;
        if (descriptor < 0) {
            // send(), not sendmsg(): the page sandbox refuses sendmsg(), the
            // only call that can carry a descriptor
            sent = ::send(socket_.get(), bytes.data(), bytes.size(), kFlags);
        } else {
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
            iovec part{const_cast<uint8_t*>(bytes.data()), bytes.size()};
            msghdr message{};
            message.msg_iov = &part;
            message.msg_iovlen = 1;
            message.msg_control = control;
            message.msg_controllen = sizeof control;
            cmsghdr* header = CMSG_FIRSTHDR(&message);
            header->cmsg_level = SOL_SOCKET;
            header->cmsg_type = SCM_RIGHTS;
            header->cmsg_len = CMSG_LEN(sizeof(int));
            std::memcpy(CMSG_DATA(header), &descriptor, sizeof(int));
            sent = ::sendmsg(socket_.get(), &message, kFlags);
        }
        if (sent == static_cast<ssize_t>(bytes.size())) {
            if (descriptor >= 0) sentDescriptors_.push_back(sentBytes_);
            sentBytes_ += bytes.size();
            return Step::Done;
        }
        if (sent >= 0) return Step::Broken;   // a packet goes whole or not at all
        if (errno == EINTR) continue;
        if (errno == EAGAIN) return Step::WaitForRoom;
        // Not this peer's fault. ETOOMANYREFS: too many unread descriptors of
        // this user, perhaps sent by another program.
        if (errno == ENOBUFS || errno == ENOMEM || errno == ETOOMANYREFS) return Step::WaitForTime;
        return Step::Broken;
    }
}

SendResult Channel::endSending() {
    sendEnded_ = true;
    queue_.clear();
    queuedBytes_ = 0;
    queuedDescriptors_ = 0;
    return SendResult::Closed;
}

SendResult Channel::flushLocked() {
    if (sendEnded_) return SendResult::Closed;
    while (!queue_.empty()) {
        if (closed_) return SendResult::Closed;
        const Outgoing& next = queue_.front();
        const Step step = transmit(next.bytes, next.descriptor.get());
        if (step == Step::Broken) return endSending();
        if (step != Step::Done) {
            waitsForTime_ = step == Step::WaitForTime;
            return SendResult::Queued;
        }
        queuedBytes_ -= next.bytes.size();
        if (next.descriptor) --queuedDescriptors_;
        queue_.pop_front();
    }
    return closed_ ? SendResult::Closed : SendResult::Sent;
}

SendResult Channel::flush() {
    std::lock_guard lock(sendMutex_);
    return flushLocked();
}

bool Channel::wantsWrite() const {
    std::lock_guard lock(sendMutex_);
    return !queue_.empty() && !waitsForTime_;
}

bool Channel::wantsRetry() const {
    std::lock_guard lock(sendMutex_);
    return !queue_.empty() && waitsForTime_;
}

SendResult Channel::send(MessageType type, std::span<const uint8_t> payload, int descriptor) {
    const MessageRule* rule = ruleFor(static_cast<uint16_t>(type));
    if (!rule || rule->sender != options_.side || rule->pipe != options_.pipe ||
        payload.size() > rule->maxPayload || rule->carriesDescriptor != (descriptor >= 0))
        return SendResult::Refused;

    std::lock_guard lock(sendMutex_);
    if (closed_) return SendResult::Closed;
    if (flushLocked() == SendResult::Closed) return SendResult::Closed;

    // The sequence number is used only once the message is taken, so a
    // refused one leaves no gap that the other side would call a violation
    std::vector<uint8_t> bytes = encodeMessage(type, nextSend_, payload);
    if (queue_.empty()) {
        const Step step = transmit(bytes, descriptor);
        if (step == Step::Broken) return endSending();
        if (step == Step::Done) {
            ++nextSend_;
            return SendResult::Sent;
        }
        waitsForTime_ = step == Step::WaitForTime;
    }
    if (queue_.size() >= options_.mostQueuedMessages || options_.mostQueuedBytes < bytes.size() ||
        queuedBytes_ > options_.mostQueuedBytes - bytes.size() ||
        (descriptor >= 0 && queuedDescriptors_ >= options_.mostQueuedDescriptors))
        return SendResult::QueueFull;
    Outgoing waiting;
    if (descriptor >= 0) {
        waiting.descriptor.reset(fcntl(descriptor, F_DUPFD_CLOEXEC, 0));   // the caller keeps its own
        if (!waiting.descriptor) return SendResult::QueueFull;
        ++queuedDescriptors_;
    }
    queuedBytes_ += bytes.size();
    waiting.bytes = std::move(bytes);
    queue_.push_back(std::move(waiting));
    ++nextSend_;
    return SendResult::Queued;
}

SendResult Channel::sendWaiting(MessageType type, std::span<const uint8_t> payload,
                                std::chrono::milliseconds timeout) {
    if (options_.side == Side::Browser) return SendResult::Refused;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point end = deadlineAfter(timeout);
    SendResult result = send(type, payload);
    bool taken = result != SendResult::QueueFull;
    while (result == SendResult::Queued || result == SendResult::QueueFull) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) break;
        const bool byTime = wantsRetry();
        pollfd wait{socket_.get(), static_cast<short>(byTime ? 0 : POLLOUT), 0};   // 0 still wakes on close()
        ::poll(&wait, 1, static_cast<int>(std::min<long long>(left, byTime ? kRetryDelay.count() : 1000)));
        if (taken) {
            result = flush();
        } else {
            result = send(type, payload);
            taken = result != SendResult::QueueFull;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Receiving
// ---------------------------------------------------------------------------

ReceiveResult Channel::fail(std::string why) {
    violation_ = std::move(why);
    close();
    return ReceiveResult::Violation;
}

ReceiveResult Channel::receive(Message& out) {
    if (!violation_.empty()) return ReceiveResult::Violation;
    if (closed_) return ReceiveResult::Closed;

    const bool takesDescriptors = options_.side == Side::Page;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    iovec part{buffer_.data(), buffer_.size()};
    msghdr message{};
    ssize_t size = -1;
    for (int attempt = 0; size < 0; ++attempt) {
        message = {};
        message.msg_iov = &part;
        message.msg_iovlen = 1;
        if (takesDescriptors) {
            // CMSG_LEN, not CMSG_SPACE: the padding would hold a second one
            message.msg_control = control;
            message.msg_controllen = CMSG_LEN(sizeof(int));
        }
        size = ::recvmsg(socket_.get(), &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (size >= 0 || errno == EINTR) continue;
        if (errno == EAGAIN) return ReceiveResult::Empty;
        // Reported once when the peer closed without reading everything; what
        // it sent before that is still there
        if (errno == ECONNRESET && attempt < 8) continue;
        close();
        return ReceiveResult::Closed;
    }

    UniqueFd descriptor;
    bool strangeControl = false;
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        const bool one = header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
                         header->cmsg_len == CMSG_LEN(sizeof(int)) && !descriptor;
        if (!one) {
            strangeControl = true;
            continue;
        }
        int fd = -1;
        std::memcpy(&fd, CMSG_DATA(header), sizeof fd);
        descriptor.reset(fd);
    }
    if (message.msg_flags & MSG_CTRUNC || strangeControl)
        return fail(takesDescriptors ? "more control data than one descriptor" : "a page sent a descriptor");
    if (message.msg_flags & MSG_TRUNC) return fail(describe(ParseError::TooLong));
    if (size == 0) {   // the end of the stream, or an empty packet, which no peer of ours sends
        close();
        return ReceiveResult::Closed;
    }

    const std::span<const uint8_t> bytes(buffer_.data(), static_cast<size_t>(size));
    const ParseError error = parseMessage(bytes, accepted_, nextReceive_, out);
    if (error != ParseError::None) return fail(describe(error));
    if (ruleFor(static_cast<uint16_t>(out.type))->carriesDescriptor != static_cast<bool>(descriptor))
        return fail("descriptor missing or not expected");
    out.descriptor = std::move(descriptor);
    ++nextReceive_;
    return ReceiveResult::Message;
}

} // namespace Zepra::Ipc
