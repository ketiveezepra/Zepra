// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file rpc.cpp
 * @brief Request numbers, waiting callers and open requests
 */

#include "rpc.hpp"

#include "deadline.hpp"

#include <poll.h>

#include <cerrno>

namespace Zepra::Ipc {

namespace {

constexpr size_t kIdSize = 8;

void putId(std::vector<uint8_t>& out, uint64_t id) {
    for (size_t i = 0; i < kIdSize; ++i) out.push_back(static_cast<uint8_t>(id >> (8 * i)));
}

} // namespace

// ---------------------------------------------------------------------------
// Page side
// ---------------------------------------------------------------------------

RpcClient::RpcClient(Channel& channel) : channel_(channel), reader_([this] { readAnswers(); }) {}

RpcClient::~RpcClient() {
    channel_.close();
    reader_.join();
}

std::optional<RpcClient::Answer> RpcClient::call(MessageType type, std::span<const uint8_t> body,
                                                 std::chrono::milliseconds timeout) {
    if (body.size() > kMaxRequestBody) return std::nullopt;
    const auto end = deadlineAfter(timeout);

    Waiter waiter;
    uint64_t id = 0;
    {
        std::lock_guard lock(mutex_);
        if (ended_) return std::nullopt;
        id = nextId_++;
        waiters_.emplace(id, &waiter);
    }
    std::vector<uint8_t> payload;
    payload.reserve(kIdSize + body.size());
    putId(payload, id);
    payload.insert(payload.end(), body.begin(), body.end());
    const SendResult sent = channel_.sendWaiting(type, payload, timeout);

    std::unique_lock lock(mutex_);
    if (sent == SendResult::Sent || sent == SendResult::Queued)
        waiter.wake.wait_until(lock, end, [&] { return waiter.answer || ended_; });
    waiters_.erase(id);
    return std::move(waiter.answer);
}

void RpcClient::readAnswers() {
    for (;;) {
        // Read before the first wait: a channel that was never usable says so
        // here, while a poll() on its descriptor might never return
        Message message;
        ReceiveResult result;
        while ((result = channel_.receive(message)) == ReceiveResult::Message) {
            Reader reader(message.payload);
            const uint64_t id = reader.u64();
            const uint8_t status = reader.u8();
            if (message.type != MessageType::Reply || !reader.ok() || status > static_cast<uint8_t>(RpcStatus::Failed))
                continue;
            std::lock_guard lock(mutex_);
            const auto found = waiters_.find(id);
            if (found == waiters_.end()) continue;   // the caller stopped waiting
            found->second->answer = Answer{static_cast<RpcStatus>(status),
                                           {message.payload.begin() + kIdSize + 1, message.payload.end()}};
            found->second->wake.notify_one();
        }
        if (result != ReceiveResult::Empty) break;
        pollfd wait{channel_.fd(), POLLIN, 0};
        if (::poll(&wait, 1, -1) < 0 && errno != EINTR) break;
    }
    std::lock_guard lock(mutex_);
    ended_ = true;
    for (auto& [id, waiter] : waiters_) waiter->wake.notify_one();
}

// ---------------------------------------------------------------------------
// Browser side
// ---------------------------------------------------------------------------

RpcRequests::Accept RpcRequests::accept(Message message, Request& out) {
    Reader reader(message.payload);
    const uint64_t id = reader.u64();
    if (!reader.ok() || id == 0) return Accept::Malformed;
    if (open_.contains(id)) return Accept::RepeatedId;
    if (open_.size() >= mostOpen_) return Accept::TooManyOpen;
    open_.insert(id);
    out.type = message.type;
    out.id = id;
    out.body.assign(message.payload.begin() + kIdSize, message.payload.end());
    return Accept::Ok;
}

SendResult RpcRequests::answer(Channel& channel, uint64_t id, RpcStatus status, std::span<const uint8_t> body) {
    if (body.size() > kMaxReplyBody || !open_.contains(id)) return SendResult::Refused;
    std::vector<uint8_t> payload;
    payload.reserve(kIdSize + 1 + body.size());
    putId(payload, id);
    payload.push_back(static_cast<uint8_t>(status));
    payload.insert(payload.end(), body.begin(), body.end());
    const SendResult result = channel.send(MessageType::Reply, payload);
    if (result == SendResult::Sent || result == SendResult::Queued) open_.erase(id);
    return result;
}

} // namespace Zepra::Ipc
