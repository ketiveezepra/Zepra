// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file rpc.hpp
 * @brief Requests from a page process and the browser's answers
 *
 * A request's payload starts with a request number the page picks; the Reply
 * repeats it. Many requests can be open at once and are answered in any
 * order.
 */

#pragma once

#include "channel.hpp"

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace Zepra::Ipc {

enum class RpcStatus : uint8_t { Ok = 0, Refused = 1, Failed = 2 };

/// The most bytes one request or one answer can carry after its own fields
constexpr size_t kMaxRequestBody = kMaxPayloadSize - 8;
constexpr size_t kMaxReplyBody = kMaxPayloadSize - 9;

/// Page side. Owns the thread that reads the channel.
class RpcClient {
public:
    struct Answer {
        RpcStatus status = RpcStatus::Failed;
        std::vector<uint8_t> body;
    };

    explicit RpcClient(Channel& channel);
    ~RpcClient();   // ends the channel; open calls return nothing
    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    /// Nothing when the time is over, the request could not be sent or the
    /// channel ended. Any thread, any number at a time. milliseconds::max()
    /// waits until there is an answer, for a dialog.
    std::optional<Answer> call(MessageType type, std::span<const uint8_t> body, std::chrono::milliseconds timeout);

private:
    struct Waiter {
        std::condition_variable wake;
        std::optional<Answer> answer;
    };
    void readAnswers();

    Channel& channel_;
    std::mutex mutex_;
    std::map<uint64_t, Waiter*> waiters_;
    uint64_t nextId_ = 1;
    bool ended_ = false;
    std::thread reader_;
};

/// Browser side: the open requests of one page process. One thread.
class RpcRequests {
public:
    struct Request {
        MessageType type{};
        uint64_t id = 0;
        std::vector<uint8_t> body;
    };
    /// Everything but Ok means a broken or hostile page: end its process
    enum class Accept { Ok, Malformed, RepeatedId, TooManyOpen };

    explicit RpcRequests(size_t mostOpen) : mostOpen_(mostOpen) {}

    Accept accept(Message message, Request& out);
    /// Answers an open request; Refused when `id` is not open or `body` is too large
    SendResult answer(Channel& channel, uint64_t id, RpcStatus status, std::span<const uint8_t> body);
    size_t open() const { return open_.size(); }

private:
    size_t mostOpen_;
    std::set<uint64_t> open_;
};

} // namespace Zepra::Ipc
