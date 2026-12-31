// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file ipc_tests.cpp
 * @brief Messages, channels, requests, shared memory and the launcher that
 *        connect the browser to a page process
 *
 * The launcher tests start this same program again; see runChild().
 *
 * Not tested, because no test can make it happen when it wants to: a browser
 * that ends, or gets a signal, between the clone and the first steps of the
 * new process, and a kernel without memory for a packet.
 */

#include "channel.hpp"
#include "message.hpp"
#include "process_launcher.hpp"
#include "rpc.hpp"
#include "shared_memory.hpp"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <random>
#include <set>
#include <thread>

using namespace Zepra::Ipc;
using namespace std::chrono_literals;

extern char** environ;

namespace {

using Bytes = std::vector<uint8_t>;

const TypeSet kToBrowser = acceptedTypes(Side::Browser, Pipe::Events, LockKind::Web);
const ChannelOptions kBrowserEvents{Side::Browser, Pipe::Events, LockKind::Web};
const ChannelOptions kPageEvents{Side::Page, Pipe::Events, LockKind::Web};
const ChannelOptions kBrowserRpc{Side::Browser, Pipe::Rpc, LockKind::Web};
const ChannelOptions kPageRpc{Side::Page, Pipe::Rpc, LockKind::Web};

Bytes bytesOf(std::string_view text) { return {text.begin(), text.end()}; }

// This process's open descriptors, "number -> what it is"
std::set<std::string> openDescriptors() {
    std::set<std::string> open;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code gone;
        const auto target = std::filesystem::read_symlink(entry.path(), gone);
        if (!gone && target.string().find("/fd") == std::string::npos)   // not the folder being listed
            open.insert(entry.path().filename().string() + " -> " + target.string());
    }
    return open;
}

ReceiveResult receiveWithin(Channel& channel, Message& message, std::chrono::milliseconds timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const ReceiveResult result = channel.receive(message);
        if (result != ReceiveResult::Empty || std::chrono::steady_clock::now() > end) return result;
        pollfd wait{channel.fd(), POLLIN, 0};
        ::poll(&wait, 1, 100);
    }
}

struct Ends {
    UniqueFd first, second;
    Ends() { EXPECT_TRUE(Channel::makePair(first, second)); }
};

// Lowers this process's descriptor limit, 1024 on many systems, for one test
class DescriptorLimit {
public:
    explicit DescriptorLimit(rlim_t most) {
        EXPECT_EQ(getrlimit(RLIMIT_NOFILE, &before_), 0);
        const rlimit now{most, before_.rlim_max};
        EXPECT_EQ(setrlimit(RLIMIT_NOFILE, &now), 0);
    }
    ~DescriptorLimit() { setrlimit(RLIMIT_NOFILE, &before_); }

private:
    rlimit before_{};
};

UniqueFd memoryWith(std::string_view text) {
    UniqueFd memory(memfd_create("test", MFD_CLOEXEC));
    EXPECT_EQ(pwrite(memory.get(), text.data(), text.size(), 0), static_cast<ssize_t>(text.size()));
    return memory;
}

ino_t inodeOf(int fd) {
    struct stat facts {};
    return fstat(fd, &facts) == 0 ? facts.st_ino : 0;
}

// Sends large messages until one has to wait in the queue
void fillSocket(Channel& channel) {
    SendResult result = SendResult::Sent;
    for (int i = 0; i < 1000 && result == SendResult::Sent; ++i) result = channel.send(MessageType::Commit, Bytes(50'000));
    ASSERT_EQ(result, SendResult::Queued);
}

// ---------------------------------------------------------------------------
// The started program
// ---------------------------------------------------------------------------

std::string statusLine(const char* name) {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
        if (line.starts_with(name)) return line;
    return {};
}

int runChild(int count, char** arguments) {
    const std::string mode = count > 2 ? arguments[2] : "";
    if (mode == "exit") return 7;
    if (mode == "signal") raise(SIGTERM);
    if (mode == "replaced") {   // this program is a copy; an update puts another file in its place
        std::error_code failed;
        std::filesystem::rename(arguments[3], arguments[4], failed);
        const UniqueFd own = openOwnProgram();
        LaunchResult again = launch({own.get(), {"again", "--child", "exit"}, {}, {}});
        const auto status = again.process.waitFor(20s);
        return !failed && again.error == LaunchError::None && status && status->code == 7 ? 0 : 1;
    }

    // Before anything here opens a descriptor
    std::string inventory;
    for (const std::string& one : openDescriptors()) inventory += "fd " + one + "\n";

    Channel channel(UniqueFd(3), kPageEvents);
    if (mode == "inventory") {
        for (char** one = environ; *one; ++one) inventory += "env " + std::string(*one) + "\n";
        for (int i = 3; i < count; ++i) inventory += "arg " + std::string(arguments[i]) + "\n";
        inventory += statusLine("SigBlk") + "\n" + statusLine("SigIgn") + "\n";
        int deathSignal = 0;
        prctl(PR_GET_PDEATHSIG, &deathSignal);
        inventory += "death " + std::to_string(deathSignal) + "\n";
        rlimit core{1, 1};
        getrlimit(RLIMIT_CORE, &core);
        inventory += "core " + std::to_string(core.rlim_cur) + " " + std::to_string(core.rlim_max) + "\n";
        inventory += "session " + std::string(getsid(0) == getpid() ? "own" : "shared") + "\n";
        inventory += statusLine("Umask") + "\n";
        inventory += "folder " + std::filesystem::current_path().string() + "\n";
        channel.send(MessageType::Console, Writer().string(inventory).payload());
        return 0;
    }
    UniqueFd own;
    LaunchResult below;
    if (mode == "middle") {   // plays the browser; 4 is a pipe only the process below keeps
        own = openOwnProgram();
        below = launch({own.get(), {"below", "--child", "sleep"}, {}, {{3, 3}, {4, 4}}});
        ::close(4);
        if (below.error != LaunchError::None) return 9;
    }
    if (mode == "traceable") prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    if (mode == "trace" && ptrace(PTRACE_SEIZE, std::stoi(arguments[3]), 0, 0) != 0) return 9;
    channel.send(MessageType::Ready, {});
    for (;;) pause();   // reads nothing
}

LaunchOptions childOptions(const UniqueFd& program, std::vector<std::string> arguments) {
    LaunchOptions options;
    options.program = program.get();
    options.arguments = {"zepra-ipc-child", "--child"};
    options.arguments.insert(options.arguments.end(), arguments.begin(), arguments.end());
    return options;
}

} // namespace

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

TEST(IpcMessage, RoundTrip) {
    Writer writer;
    writer.u8(7).u32(0xDEADBEEF).u64(~0ULL).boolean(true).string("h\xC3\xA9llo").bytes(Bytes{0, 255});
    ASSERT_TRUE(writer.ok());
    const Bytes packet = encodeMessage(MessageType::Console, 5, writer.payload());
    Message message;
    ASSERT_EQ(parseMessage(packet, kToBrowser, 5, message), ParseError::None);
    EXPECT_EQ(message.type, MessageType::Console);
    EXPECT_EQ(message.sequence, 5u);
    Reader reader(message.payload);
    EXPECT_EQ(reader.u8(), 7);
    EXPECT_EQ(reader.u32(), 0xDEADBEEF);
    EXPECT_EQ(reader.u64(), ~0ULL);
    EXPECT_TRUE(reader.boolean());
    EXPECT_EQ(reader.string(100), "h\xC3\xA9llo");
    EXPECT_FALSE(reader.finished());
    EXPECT_EQ(reader.bytes(2), (Bytes{0, 255}));
    EXPECT_TRUE(reader.finished());
}

TEST(IpcMessage, EveryDamagedHeaderIsRefused) {
    const Bytes good = encodeMessage(MessageType::Title, 1, bytesOf("abc"));
    const auto parse = [](const Bytes& bytes) {
        Message message;
        message.type = MessageType::Unload;
        const ParseError error = parseMessage(bytes, kToBrowser, 1, message);
        EXPECT_TRUE(error == ParseError::None || message.type == MessageType::Unload) << "changed on failure";
        return error;
    };
    const auto with = [&](size_t at, uint8_t value) {
        Bytes bytes = good;
        bytes[at] = value;
        return bytes;
    };
    ASSERT_EQ(parse(good), ParseError::None);
    for (size_t size = 0; size < kHeaderSize; ++size)
        EXPECT_EQ(parse({good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)}), ParseError::TooShort);
    for (size_t size = kHeaderSize; size < good.size(); ++size)
        EXPECT_EQ(parse({good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size)}), ParseError::BadLength);
    EXPECT_EQ(parse(with(0, 'X')), ParseError::BadMagic);
    EXPECT_EQ(parse(with(6, 1)), ParseError::BadReserved);
    EXPECT_EQ(parse(with(8, 2)), ParseError::BadLength);
    EXPECT_EQ(parse(with(11, 0xFF)), ParseError::BadLength);
    EXPECT_EQ(parse(with(4, 0)), ParseError::UnknownType);
    EXPECT_EQ(parse(with(5, 0xFF)), ParseError::UnknownType);
    EXPECT_EQ(parse(with(4, static_cast<uint8_t>(MessageType::Commit))), ParseError::RefusedType);
    EXPECT_EQ(parse(with(4, static_cast<uint8_t>(MessageType::Fetch))), ParseError::RefusedType);   // other pipe
    EXPECT_EQ(parse(with(12, 2)), ParseError::BadSequence);
    EXPECT_EQ(parse(with(19, 1)), ParseError::BadSequence);

    Bytes large = encodeMessage(MessageType::Commit, 1, Bytes(kMaxPayloadSize));
    ASSERT_EQ(large.size(), kMaxMessageSize);
    large[4] = static_cast<uint8_t>(MessageType::Title);
    EXPECT_EQ(parse(large), ParseError::PayloadTooLarge);
    large.push_back(0);
    EXPECT_EQ(parse(large), ParseError::TooLong);
    EXPECT_TRUE(encodeMessage(MessageType::Commit, 1, Bytes(kMaxPayloadSize + 1)).empty());
    EXPECT_TRUE(encodeMessage(MessageType::Title, 1, Bytes(kMaxPayloadSize)).empty());
}

TEST(IpcMessage, RandomBytesNeverPassUnlessWellFormed) {
    std::mt19937 random(1);
    const Bytes good = encodeMessage(MessageType::Console, 1, Writer().u32(9).string("text").bytes(Bytes(40)).payload());
    size_t passed = 0;
    for (int round = 0; round < 200'000; ++round) {
        Bytes bytes = good;
        for (unsigned changes = random() % 4; changes > 0; --changes)
            bytes[random() % bytes.size()] = static_cast<uint8_t>(random());
        if (random() % 4 == 0) bytes.resize(random() % (2 * good.size()));
        Message message;
        if (parseMessage(bytes, kToBrowser, 1, message) != ParseError::None) continue;
        ++passed;
        ASSERT_EQ(encodeMessage(message.type, message.sequence, message.payload), bytes);
        Reader reader(message.payload);
        reader.u32();
        const std::string text = reader.string(1000);
        ASSERT_TRUE(isValidUtf8(text));
        reader.bytes(1000);
        ASSERT_TRUE(!reader.finished() || text.size() + 12 <= message.payload.size());
    }
    EXPECT_GT(passed, 0u);
}

TEST(IpcMessage, ReaderFailuresAreFinal) {
    const Bytes hugeLength = Writer().u32(0xFFFFFFFF).u32(1).payload();
    Reader reader(hugeLength);
    EXPECT_TRUE(reader.bytes(SIZE_MAX).empty());
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_FALSE(reader.finished());

    const Bytes five = Writer().string("12345").payload();
    Reader tooLong(five);
    EXPECT_EQ(tooLong.string(4), "");
    EXPECT_FALSE(tooLong.ok());

    const Bytes two = {2};
    Reader notBoolean(two);
    EXPECT_FALSE(notBoolean.boolean());
    EXPECT_FALSE(notBoolean.ok());

    const Bytes badText = Writer().bytes(Bytes{0xC0, 0x80}).payload();
    Reader text(badText);
    EXPECT_EQ(text.string(10), "");
    EXPECT_FALSE(text.ok());

    Writer writer;
    EXPECT_FALSE(writer.string("\xFF").ok());
    EXPECT_TRUE(writer.u8(1).payload().empty());
    Writer full;
    EXPECT_TRUE(full.bytes(Bytes(kMaxPayloadSize - 4)).ok());
    EXPECT_FALSE(full.u8(1).ok());
}

TEST(IpcMessage, Utf8) {
    for (const char* good : {"", "a", "\xC2\x80", "\xDF\xBF", "\xE0\xA0\x80", "\xED\x9F\xBF", "\xEE\x80\x80", "\xEF\xBF\xBF",
                             "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"})
        EXPECT_TRUE(isValidUtf8(good)) << good;
    for (const char* bad : {"\x80", "\xC0\x80", "\xC1\xBF", "\xC2", "\xE0\x9F\xBF", "\xE2\x82", "\xED\xA0\x80",
                            "\xED\xBF\xBF", "\xF0\x8F\xBF\xBF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF", "a\xC3("})
        EXPECT_FALSE(isValidUtf8(bad)) << bad;
}

// Browser and page may come from different builds for a moment; numbers never move
TEST(IpcMessage, NumbersAreTheWireFormat) {
    const auto number = [](MessageType type) { return static_cast<int>(type); };
    EXPECT_EQ(number(MessageType::Unload), 15);
    EXPECT_EQ(number(MessageType::FrameDone), 16);
    EXPECT_EQ(number(MessageType::EditCommand), 19);
    EXPECT_EQ(number(MessageType::AudioRequest), 57);
    EXPECT_EQ(number(MessageType::HistoryTraverse), 58);
    EXPECT_EQ(number(MessageType::DocumentGone), 61);
    EXPECT_EQ(number(MessageType::LockRequest), 92);
    EXPECT_EQ(number(MessageType::BodyRead), 93);
    EXPECT_EQ(number(MessageType::DocumentPolicies), 98);
    EXPECT_EQ(number(MessageType::Reply), 110);
}

TEST(IpcMessage, LocksDecideWhatAPageMayAsk) {
    const auto may = [](LockKind lock, Pipe pipe, MessageType type) {
        return acceptedTypes(Side::Browser, pipe, lock).test(static_cast<size_t>(type));
    };
    for (MessageType type : {MessageType::CookieGet, MessageType::CookieSet, MessageType::StorageSnapshot,
                             MessageType::IdbOp, MessageType::LockRequest, MessageType::StorageOp}) {
        EXPECT_TRUE(may(LockKind::Web, Pipe::Rpc, type));
        EXPECT_FALSE(may(LockKind::Opaque, Pipe::Rpc, type));
        EXPECT_FALSE(may(LockKind::Web, Pipe::Events, type));
    }
    for (MessageType type : {MessageType::CookieGet, MessageType::CookieSet})
        EXPECT_FALSE(may(LockKind::File, Pipe::Rpc, type));
    EXPECT_TRUE(may(LockKind::File, Pipe::Rpc, MessageType::StorageOp));
    for (LockKind lock : {LockKind::Web, LockKind::Opaque, LockKind::File}) {
        for (MessageType type : {MessageType::BodyRead, MessageType::UploadChunk, MessageType::FrameDocument,
                                 MessageType::LocalDocument, MessageType::DocumentPolicies})
            EXPECT_TRUE(may(lock, Pipe::Rpc, type) && !may(lock, Pipe::Events, type));
        for (MessageType type : {MessageType::HistoryTraverse, MessageType::CopyText, MessageType::LoadState,
                                 MessageType::DocumentGone})
            EXPECT_TRUE(may(lock, Pipe::Events, type) && !may(lock, Pipe::Rpc, type));
        for (MessageType type : {MessageType::FrameDone, MessageType::Environment, MessageType::ShowEntry,
                                 MessageType::EditCommand}) {
            EXPECT_TRUE(acceptedTypes(Side::Page, Pipe::Events, lock).test(static_cast<size_t>(type)));
            EXPECT_FALSE(may(lock, Pipe::Events, type));
        }
    }
    EXPECT_FALSE(may(LockKind::Opaque, Pipe::Events, MessageType::StorageWrite));
    EXPECT_TRUE(may(LockKind::Opaque, Pipe::Rpc, MessageType::Fetch));
    // No type goes both ways, and nothing a page sends may carry a descriptor
    for (LockKind lock : {LockKind::Web, LockKind::Opaque, LockKind::File})
        for (Pipe pipe : {Pipe::Events, Pipe::Rpc}) {
            const TypeSet fromPage = acceptedTypes(Side::Browser, pipe, lock);
            EXPECT_TRUE((fromPage & acceptedTypes(Side::Page, pipe, lock)).none());
            for (size_t type = 0; type < kMessageTypeLimit; ++type)
                EXPECT_FALSE(fromPage.test(type) && ruleFor(static_cast<uint16_t>(type))->carriesDescriptor);
        }
}

// ---------------------------------------------------------------------------
// Channels
// ---------------------------------------------------------------------------

TEST(IpcChannel, MessagesArriveInOrder) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    Channel page(std::move(ends.second), kPageEvents);
    Message message;
    EXPECT_EQ(browser.receive(message), ReceiveResult::Empty);
    for (uint32_t i = 0; i < 20; ++i)
        ASSERT_EQ(page.send(MessageType::Title, Writer().u32(i).payload()), SendResult::Sent);
    ASSERT_EQ(browser.send(MessageType::Commit, Bytes(kMaxPayloadSize, 3)), SendResult::Sent);
    for (uint32_t i = 0; i < 20; ++i) {
        ASSERT_EQ(browser.receive(message), ReceiveResult::Message);
        EXPECT_EQ(Reader(message.payload).u32(), i);
    }
    ASSERT_EQ(page.receive(message), ReceiveResult::Message);
    EXPECT_EQ(message.payload, Bytes(kMaxPayloadSize, 3));
    page.close();
    EXPECT_EQ(browser.receive(message), ReceiveResult::Closed);
    EXPECT_EQ(browser.send(MessageType::Unload, {}), SendResult::Closed);
}

TEST(IpcChannel, LastMessagesOfAnEndedPeerAreRead) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    {
        Channel page(std::move(ends.second), kPageEvents);
        ASSERT_EQ(browser.send(MessageType::Unload, {}), SendResult::Sent);   // never read: gives ECONNRESET
        ASSERT_EQ(page.send(MessageType::Title, bytesOf("last")), SendResult::Sent);
    }
    // Read first: a send would use up the error
    Message message;
    ASSERT_EQ(browser.receive(message), ReceiveResult::Message);
    EXPECT_EQ(message.payload, bytesOf("last"));
    EXPECT_EQ(browser.send(MessageType::Unload, {}), SendResult::Closed);
    EXPECT_EQ(browser.receive(message), ReceiveResult::Closed);
}

TEST(IpcChannel, OnlyConnectedSeqpacketSockets) {
    int stream[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stream), 0);
    const UniqueFd other(stream[1]);
    EXPECT_TRUE(Channel(UniqueFd(stream[0]), kBrowserEvents).closed());
    EXPECT_TRUE(Channel(UniqueFd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)), kBrowserEvents).closed());
    EXPECT_TRUE(Channel(UniqueFd(::open("/dev/null", O_RDWR | O_CLOEXEC)), kBrowserEvents).closed());
    Channel none(UniqueFd(), kBrowserEvents);
    Message message;
    EXPECT_EQ(none.receive(message), ReceiveResult::Closed);
    EXPECT_EQ(none.send(MessageType::Unload, {}), SendResult::Closed);
}

TEST(IpcChannel, OwnMistakesAreNotSent) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    Channel page(std::move(ends.second), kPageEvents);
    EXPECT_EQ(browser.send(MessageType::Title, {}), SendResult::Refused);         // the page's type
    EXPECT_EQ(page.send(MessageType::Commit, {}), SendResult::Refused);           // the browser's type
    EXPECT_EQ(page.send(MessageType::Title, Bytes(60'000)), SendResult::Refused);   // too large for it
    EXPECT_EQ(browser.send(MessageType::SurfaceBuffer, {}), SendResult::Refused);   // descriptor missing
    EXPECT_EQ(browser.send(MessageType::Unload, {}, 0), SendResult::Refused);       // descriptor not wanted
    EXPECT_EQ(page.send(MessageType::Ready, {}, 0), SendResult::Refused);
    EXPECT_EQ(page.send(MessageType::Fetch, {}), SendResult::Refused);              // the other pipe
    EXPECT_EQ(browser.sendWaiting(MessageType::Unload, {}, 1ms), SendResult::Refused);   // must never wait
    ASSERT_EQ(browser.send(MessageType::Unload, {}), SendResult::Sent);   // and the sequence is unharmed
    Message message;
    EXPECT_EQ(page.receive(message), ReceiveResult::Message);
}

TEST(IpcChannel, MalformedPacketsEndTheChannel) {
    const Bytes first = encodeMessage(MessageType::Title, 1, {});
    // Right in every way but one byte too long: cut off, it would pass
    Bytes tooLong = encodeMessage(MessageType::PostMessage, 1, Bytes(kMaxPayloadSize));
    tooLong.push_back(0);
    const struct {
        const char* name;
        std::vector<Bytes> packets;
        ParseError why;
    } cases[] = {
        {"one byte", {{1}}, ParseError::TooShort},
        {"garbage", {Bytes(500, 0xAA)}, ParseError::BadMagic},
        {"over 64 KB", {tooLong}, ParseError::TooLong},
        {"replayed sequence", {first, first}, ParseError::BadSequence},
        {"skipped sequence", {encodeMessage(MessageType::Title, 2, {})}, ParseError::BadSequence},
        {"browser's own type", {encodeMessage(MessageType::Commit, 1, {})}, ParseError::RefusedType},
        {"type of the other pipe", {encodeMessage(MessageType::CookieGet, 1, {})}, ParseError::RefusedType},
    };
    for (const auto& one : cases) {
        SCOPED_TRACE(one.name);
        Ends ends;
        Channel browser(std::move(ends.first), kBrowserEvents);
        for (const Bytes& packet : one.packets)
            ASSERT_EQ(::send(ends.second.get(), packet.data(), packet.size(), 0), static_cast<ssize_t>(packet.size()));
        const Bytes good = encodeMessage(MessageType::Title, one.packets.size() + 1, {});
        ::send(ends.second.get(), good.data(), good.size(), 0);
        Message message;
        for (size_t i = 1; i < one.packets.size(); ++i) ASSERT_EQ(browser.receive(message), ReceiveResult::Message);
        EXPECT_EQ(browser.receive(message), ReceiveResult::Violation);
        EXPECT_EQ(browser.violation(), describe(one.why));
        EXPECT_EQ(browser.receive(message), ReceiveResult::Violation) << "a later good packet must not be read";
        EXPECT_EQ(browser.send(MessageType::Unload, {}), SendResult::Closed);
    }
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    ASSERT_EQ(::send(ends.second.get(), "", 0, 0), 0);
    Message message;
    EXPECT_EQ(browser.receive(message), ReceiveResult::Closed) << "an empty packet looks like the end";
}

namespace {

void sendWithDescriptors(int socket, const Bytes& packet, const std::vector<int>& descriptors) {
    alignas(cmsghdr) char control[CMSG_SPACE(16 * sizeof(int))] = {};
    iovec part{const_cast<uint8_t*>(packet.data()), packet.size()};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = CMSG_SPACE(descriptors.size() * sizeof(int));
    cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(descriptors.size() * sizeof(int));
    std::memcpy(CMSG_DATA(header), descriptors.data(), descriptors.size() * sizeof(int));
    ASSERT_EQ(::sendmsg(socket, &message, 0), static_cast<ssize_t>(packet.size()));
}

} // namespace

TEST(IpcChannel, DescriptorsFromAPageAreRefusedUnopened) {
    for (size_t count : {1u, 2u, 16u}) {
        Ends ends;
        Channel browser(std::move(ends.first), kBrowserEvents);
        int pipeEnds[2];
        ASSERT_EQ(pipe2(pipeEnds, O_CLOEXEC), 0);
        const UniqueFd reading(pipeEnds[0]);
        UniqueFd writing(pipeEnds[1]);
        sendWithDescriptors(ends.second.get(), encodeMessage(MessageType::Title, 1, {}),
                            std::vector<int>(count, writing.get()));
        writing.reset();
        const std::set<std::string> before = openDescriptors();
        Message message;
        EXPECT_EQ(browser.receive(message), ReceiveResult::Violation);
        EXPECT_FALSE(message.descriptor);
        EXPECT_EQ(openDescriptors(), before);
        // No copy is left anywhere: the pipe has no writer any more
        pollfd wait{reading.get(), POLLIN, 0};
        EXPECT_EQ(::poll(&wait, 1, 1000), 1);
        EXPECT_TRUE(wait.revents & POLLHUP);
    }
}

TEST(IpcChannel, DescriptorsFromAPageAreNeverOpened) {
    // A process loses its record locks on a file when it closes any of its
    // descriptors of that file. So the lock shows whether receive() had one,
    // even for a moment.
    const UniqueFd file = memoryWith("x");
    struct flock lock {};
    lock.l_type = F_WRLCK;
    ASSERT_EQ(fcntl(file.get(), F_SETLK, &lock), 0);
    const UniqueFd other(::open(("/proc/self/fd/" + std::to_string(file.get())).c_str(), O_RDWR | O_CLOEXEC));
    ASSERT_TRUE(other);
    const auto locked = [&] {
        struct flock asked {};
        asked.l_type = F_WRLCK;
        EXPECT_EQ(fcntl(other.get(), F_OFD_GETLK, &asked), 0);
        return asked.l_type != F_UNLCK;
    };
    ASSERT_TRUE(locked());
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    sendWithDescriptors(ends.second.get(), encodeMessage(MessageType::Title, 1, {}), {file.get()});
    Message message;
    EXPECT_EQ(browser.receive(message), ReceiveResult::Violation);
    EXPECT_TRUE(locked());
    UniqueFd(dup(file.get())).reset();
    EXPECT_FALSE(locked()) << "the test would not notice an opened descriptor";
}

TEST(IpcChannel, OneDescriptorFromTheBrowser) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    Channel page(std::move(ends.second), kPageEvents);
    const UniqueFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    ASSERT_EQ(browser.send(MessageType::FontData, bytesOf("x"), file.get()), SendResult::Sent);
    Message message;
    ASSERT_EQ(page.receive(message), ReceiveResult::Message);
    ASSERT_TRUE(message.descriptor);
    EXPECT_NE(fcntl(message.descriptor.get(), F_GETFD) & FD_CLOEXEC, 0);
    message.descriptor.reset();

    // Two, or one with a type that has none, or none with a type that has one
    const auto refused = [&](MessageType type, std::vector<int> descriptors) {
        Ends raw;
        Channel other(std::move(raw.second), kPageEvents);
        const Bytes packet = encodeMessage(type, 1, {});
        if (descriptors.empty()) EXPECT_GT(::send(raw.first.get(), packet.data(), packet.size(), 0), 0);
        else sendWithDescriptors(raw.first.get(), packet, descriptors);
        const std::set<std::string> before = openDescriptors();
        const ReceiveResult result = other.receive(message);
        EXPECT_EQ(openDescriptors(), before);
        return result == ReceiveResult::Violation;
    };
    EXPECT_TRUE(refused(MessageType::FontData, {file.get(), file.get()}));
    EXPECT_TRUE(refused(MessageType::Unload, {file.get()}));
    EXPECT_TRUE(refused(MessageType::FontData, {}));
}

TEST(IpcChannel, SendsToAPeerThatDoesNotReadAreBounded) {
    Ends ends;
    ChannelOptions options = kBrowserEvents;
    options.mostQueuedBytes = 1024 * 1024;
    Channel browser(std::move(ends.first), options);
    Channel page(std::move(ends.second), kPageEvents);
    const UniqueFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    const auto start = std::chrono::steady_clock::now();
    uint32_t taken = 0;
    size_t queued = 0;
    SendResult result = SendResult::Sent;
    while (taken < 1000) {
        Bytes payload = Writer().u32(taken).payload();
        payload.resize(50'000);
        result = browser.send(MessageType::Commit, payload);
        if (result != SendResult::Sent && result != SendResult::Queued) break;
        queued += result == SendResult::Queued ? payload.size() : 0;
        ++taken;
    }
    EXPECT_EQ(result, SendResult::QueueFull);
    EXPECT_GT(queued, 0u);
    EXPECT_LE(queued, options.mostQueuedBytes);
    EXPECT_TRUE(browser.wantsWrite());
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);

    // Everything that was taken arrives, in order, once the page reads
    Message message;
    uint32_t seen = 0;
    while (seen < taken) {
        browser.flush();
        ASSERT_EQ(page.receive(message), ReceiveResult::Message) << page.violation();
        ASSERT_EQ(Reader(message.payload).u32(), seen++);
    }
    EXPECT_EQ(browser.flush(), SendResult::Sent);
    EXPECT_FALSE(browser.wantsWrite());
    ASSERT_EQ(browser.send(MessageType::FontData, {}, file.get()), SendResult::Sent) << "the refused one left no gap";
    EXPECT_EQ(page.receive(message), ReceiveResult::Message);

}

TEST(IpcChannel, SmallMessagesInTheQueueAreCounted) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    size_t queued = 0;
    SendResult result = SendResult::Sent;
    for (int i = 0; i < 100'000 && result != SendResult::QueueFull; ++i) {
        result = browser.send(MessageType::Unload, {});
        queued += result == SendResult::Queued;
    }
    EXPECT_EQ(result, SendResult::QueueFull);
    EXPECT_EQ(queued, kBrowserEvents.mostQueuedMessages);
}

TEST(IpcChannel, QueuedDescriptorsArriveUnchanged) {
    const std::set<std::string> before = openDescriptors();
    {
        Ends ends;
        Channel browser(std::move(ends.first), kBrowserEvents);
        Channel page(std::move(ends.second), kPageEvents);
        fillSocket(browser);
        constexpr size_t kFiles = 12;
        std::vector<UniqueFd> files;
        std::vector<ino_t> inodes;
        for (size_t i = 0; i < kFiles; ++i) {
            files.push_back(memoryWith("file " + std::to_string(i)));
            inodes.push_back(inodeOf(files.back().get()));
            ASSERT_EQ(browser.send(MessageType::FontData, {}, files.back().get()), SendResult::Queued);
            if (i % 2 == 0) files.back().reset();   // the caller may close its own at once
        }
        size_t seen = 0;
        const auto end = std::chrono::steady_clock::now() + 20s;
        while (seen < kFiles && std::chrono::steady_clock::now() < end) {
            ASSERT_NE(browser.flush(), SendResult::Closed);
            Message message;
            const ReceiveResult result = page.receive(message);
            if (result == ReceiveResult::Empty) continue;
            ASSERT_EQ(result, ReceiveResult::Message) << page.violation();
            if (message.type != MessageType::FontData) continue;
            ASSERT_TRUE(message.descriptor);
            EXPECT_EQ(inodeOf(message.descriptor.get()), inodes[seen]);
            char text[20] = {};
            EXPECT_GT(pread(message.descriptor.get(), text, sizeof text - 1, 0), 0);
            EXPECT_EQ(text, "file " + std::to_string(seen));
            ++seen;
        }
        EXPECT_EQ(seen, kFiles);
        for (size_t i = 1; i < kFiles; i += 2) EXPECT_EQ(inodeOf(files[i].get()), inodes[i]) << "the caller's own is open";
    }
    EXPECT_EQ(openDescriptors(), before);
}

TEST(IpcChannel, PagesThatDoNotReadDoNotHarmOthers) {
    const DescriptorLimit limit(1024);   // the usual one; the count is shared with other programs of this user
    const UniqueFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    struct Pair {
        Ends ends;
        Channel browser{std::move(ends.first), kBrowserEvents};
        Channel page{std::move(ends.second), kPageEvents};
    };
    std::vector<std::unique_ptr<Pair>> hostile;
    const size_t most = kBrowserEvents.mostUnreadDescriptors + kBrowserEvents.mostQueuedDescriptors;
    for (int i = 0; i < 6; ++i) {
        hostile.push_back(std::make_unique<Pair>());
        size_t taken = 0;
        SendResult result = SendResult::Sent;
        while (taken < 1000) {
            result = hostile.back()->browser.send(MessageType::FontData, {}, file.get());
            if (result != SendResult::Sent && result != SendResult::Queued) break;
            ++taken;
        }
        EXPECT_EQ(result, SendResult::QueueFull);
        EXPECT_EQ(taken, most);
    }
    // The browser can still open things, and a page that reads gets everything
    Pair honest;
    Message message;
    for (int i = 0; i < 200; ++i) {
        ASSERT_EQ(honest.browser.send(MessageType::FontData, {}, file.get()), SendResult::Sent) << i;
        ASSERT_EQ(honest.page.receive(message), ReceiveResult::Message);
        ASSERT_TRUE(message.descriptor);
    }

    // The socket has room, so POLLOUT would not wait for anything
    Pair& late = *hostile.front();
    pollfd wait{late.browser.fd(), POLLOUT, 0};
    EXPECT_EQ(::poll(&wait, 1, 0), 1);
    EXPECT_FALSE(late.browser.wantsWrite());
    EXPECT_TRUE(late.browser.wantsRetry());
    // Once it reads after all, nothing is lost
    size_t arrived = 0;
    while (arrived < most) {
        const ReceiveResult result = late.page.receive(message);
        if (result == ReceiveResult::Empty) {
            const size_t before = arrived;
            late.browser.flush();
            ASSERT_EQ(late.page.receive(message), ReceiveResult::Message) << "stuck after " << before;
        } else {
            ASSERT_EQ(result, ReceiveResult::Message) << late.page.violation();
        }
        ASSERT_TRUE(message.descriptor);
        ++arrived;
    }
    EXPECT_EQ(late.browser.flush(), SendResult::Sent);
    EXPECT_FALSE(late.browser.wantsRetry());
    // And it may have as many again
    for (size_t i = 0; i < most; ++i)
        EXPECT_NE(late.browser.send(MessageType::FontData, {}, file.get()), SendResult::QueueFull) << i;
}

TEST(IpcChannel, TheUsersDescriptorLimitDoesNotEndAChannel) {
    // Another program can use up the user's share as well; raw sockets do it here
    const DescriptorLimit limit(300);
    const UniqueFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    auto filler = std::make_unique<Ends>();
    alignas(cmsghdr) char control[CMSG_SPACE(250 * sizeof(int))] = {};
    char byte = 0;
    iovec part{&byte, 1};
    msghdr raw{};
    raw.msg_iov = &part;
    raw.msg_iovlen = 1;
    raw.msg_control = control;
    raw.msg_controllen = sizeof control;
    cmsghdr* header = CMSG_FIRSTHDR(&raw);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(250 * sizeof(int));
    const std::vector<int> many(250, file.get());
    std::memcpy(CMSG_DATA(header), many.data(), many.size() * sizeof(int));
    int messages = 0;
    while (messages < 4 && ::sendmsg(filler->first.get(), &raw, MSG_DONTWAIT) == 1) ++messages;
    if (messages == 4) GTEST_SKIP() << "this user has no such limit";
    ASSERT_EQ(errno, ETOOMANYREFS);

    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    Channel page(std::move(ends.second), kPageEvents);
    EXPECT_EQ(browser.send(MessageType::FontData, bytesOf("first"), file.get()), SendResult::Queued);
    EXPECT_EQ(browser.send(MessageType::Unload, {}), SendResult::Queued);
    EXPECT_TRUE(browser.wantsRetry());
    EXPECT_FALSE(browser.wantsWrite());
    filler.reset();
    // The kernel may take back the unread ones a little later
    SendResult result = SendResult::Queued;
    for (int i = 0; i < 1000 && result == SendResult::Queued; ++i) {
        std::this_thread::sleep_for(kRetryDelay);
        result = browser.flush();
    }
    EXPECT_EQ(result, SendResult::Sent);
    Message message;
    ASSERT_EQ(page.receive(message), ReceiveResult::Message);
    EXPECT_TRUE(message.descriptor);
    ASSERT_EQ(page.receive(message), ReceiveResult::Message);
    EXPECT_EQ(message.type, MessageType::Unload);
}

TEST(IpcChannel, AnEndedChannelKeepsNothingQueued) {
    const UniqueFd file(::open("/dev/null", O_RDWR | O_CLOEXEC));
    for (const bool violation : {true, false}) {
        SCOPED_TRACE(violation ? "violation" : "close()");
        Ends ends;
        Channel browser(std::move(ends.first), kBrowserEvents);
        const std::set<std::string> before = openDescriptors();
        fillSocket(browser);
        for (int i = 0; i < 10; ++i)
            ASSERT_EQ(browser.send(MessageType::FontData, {}, file.get()), SendResult::Queued);
        EXPECT_TRUE(browser.wantsWrite());
        EXPECT_NE(openDescriptors(), before);
        if (violation) {
            Message message;
            ASSERT_EQ(::send(ends.second.get(), "x", 1, 0), 1);
            EXPECT_EQ(browser.receive(message), ReceiveResult::Violation);
        } else {
            browser.close();
        }
        EXPECT_FALSE(browser.wantsWrite());
        EXPECT_FALSE(browser.wantsRetry());
        EXPECT_EQ(openDescriptors(), before);
        EXPECT_EQ(browser.flush(), SendResult::Closed);
    }
}

TEST(IpcChannel, AWaitWithoutALimitWaits) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    Channel page(std::move(ends.second), kPageEvents);
    while (page.send(MessageType::PostMessage, Bytes(50'000)) == SendResult::Sent) {}
    std::thread reader([&] {
        std::this_thread::sleep_for(50ms);
        Message message;
        while (receiveWithin(browser, message, 1s) == ReceiveResult::Message) {}
    });
    EXPECT_EQ(page.sendWaiting(MessageType::Title, {}, std::chrono::milliseconds::max()), SendResult::Sent);
    page.close();
    reader.join();
}

TEST(IpcChannel, PageWaitsForRoomAndWakesOnClose) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserEvents);
    ChannelOptions options = kPageEvents;
    options.mostQueuedMessages = 1;
    Channel page(std::move(ends.second), options);
    std::thread reader([&] {
        Message message;
        for (uint32_t i = 0; i < 200; ++i) {
            if (receiveWithin(browser, message, 10s) != ReceiveResult::Message) return;
            EXPECT_EQ(Reader(message.payload).u32(), i);
        }
    });
    for (uint32_t i = 0; i < 200; ++i) {
        Bytes payload = Writer().u32(i).payload();
        payload.resize(50'000);
        ASSERT_EQ(page.sendWaiting(MessageType::PostMessage, payload, 10s), SendResult::Sent);
    }
    reader.join();
    const auto start = std::chrono::steady_clock::now();
    while (page.sendWaiting(MessageType::PostMessage, Bytes(50'000), 20ms) == SendResult::Sent) {}
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    std::thread closer([&] {
        std::this_thread::sleep_for(50ms);
        page.close();
    });
    EXPECT_EQ(page.sendWaiting(MessageType::PostMessage, Bytes(50'000), 20s), SendResult::Closed);
    closer.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 10s);
}

// ---------------------------------------------------------------------------
// Requests and answers
// ---------------------------------------------------------------------------

TEST(IpcRpc, ManyRequestsAnsweredOutOfOrder) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserRpc);
    Channel page(std::move(ends.second), kPageRpc);
    constexpr size_t kThreads = 16, kCalls = 50;
    std::atomic<bool> stop{false};
    std::thread server([&] {
        RpcRequests requests(kThreads);
        std::vector<RpcRequests::Request> held;
        std::mt19937 random(2);
        while (!stop) {
            Message message;
            while (browser.receive(message) == ReceiveResult::Message) {
                held.emplace_back();
                ASSERT_EQ(requests.accept(std::move(message), held.back()), RpcRequests::Accept::Ok);
            }
            std::shuffle(held.begin(), held.end(), random);
            while (!held.empty()) {
                ASSERT_EQ(requests.answer(browser, held.back().id, RpcStatus::Ok, held.back().body), SendResult::Sent);
                EXPECT_EQ(requests.answer(browser, held.back().id, RpcStatus::Ok, {}), SendResult::Refused);
                held.pop_back();
            }
            EXPECT_EQ(requests.open(), 0u);
            pollfd wait{browser.fd(), POLLIN, 0};
            ::poll(&wait, 1, 20);
        }
    });
    std::atomic<size_t> right{0};
    {
        RpcClient client(page);
        std::vector<std::thread> callers;
        for (size_t t = 0; t < kThreads; ++t)
            callers.emplace_back([&, t] {
                for (size_t i = 0; i < kCalls; ++i) {
                    const Bytes body = Writer().u32(static_cast<uint32_t>(t * 1000 + i)).payload();
                    const auto answer = client.call(MessageType::Fetch, body, 20s);
                    if (answer && answer->status == RpcStatus::Ok && answer->body == body) ++right;
                }
            });
        for (std::thread& one : callers) one.join();
    }
    stop = true;
    server.join();
    EXPECT_EQ(right, kThreads * kCalls);
}

TEST(IpcRpc, CallsEndWithoutAnAnswer) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserRpc);
    Channel page(std::move(ends.second), kPageRpc);
    RpcClient client(page);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(client.call(MessageType::Fetch, {}, 20ms));
    EXPECT_FALSE(client.call(MessageType::Title, {}, 20s)) << "not a request";
    std::thread closer([&] {
        std::this_thread::sleep_for(50ms);
        browser.close();
    });
    EXPECT_FALSE(client.call(MessageType::Fetch, {}, 20s));
    closer.join();
    EXPECT_FALSE(client.call(MessageType::Fetch, {}, 20s));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 10s);
}

TEST(IpcRpc, AnUnusableChannelEndsTheClient) {
    int stream[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stream), 0);
    const UniqueFd quiet(stream[1]);
    for (const int fd : {-1, stream[0]}) {
        // In a thread of its own, so that a client that hangs fails the test
        std::packaged_task<bool()> task([fd] {
            Channel channel(UniqueFd(fd), kPageRpc);
            RpcClient client(channel);
            return client.call(MessageType::Fetch, {}, 20s).has_value();
        });
        std::future<bool> answered = task.get_future();
        std::thread(std::move(task)).detach();
        ASSERT_EQ(answered.wait_for(10s), std::future_status::ready) << "descriptor " << fd;
        EXPECT_FALSE(answered.get());
    }
}

TEST(IpcRpc, ACallWithoutALimitWaitsForTheAnswer) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserRpc);
    Channel page(std::move(ends.second), kPageRpc);
    std::thread server([&] {
        RpcRequests requests(1);
        RpcRequests::Request request;
        Message message;
        ASSERT_EQ(receiveWithin(browser, message, 20s), ReceiveResult::Message);
        ASSERT_EQ(requests.accept(std::move(message), request), RpcRequests::Accept::Ok);
        std::this_thread::sleep_for(50ms);   // the user reads the dialog
        EXPECT_EQ(requests.answer(browser, request.id, RpcStatus::Ok, bytesOf("yes")), SendResult::Sent);
    });
    {
        RpcClient client(page);
        const auto answer = client.call(MessageType::Dialog, {}, std::chrono::milliseconds::max());
        EXPECT_TRUE(answer && answer->body == bytesOf("yes"));
        server.join();
    }
}

TEST(IpcRpc, AnAnswerThatWasNotTakenCanBeSentAgain) {
    Ends ends;
    Channel browser(std::move(ends.first), kBrowserRpc);
    Channel page(std::move(ends.second), kPageRpc);
    RpcRequests requests(200);
    RpcRequests::Request request;
    Message message;
    const auto ask = [&](uint64_t id) {
        return page.send(MessageType::Fetch, Writer().u64(id).payload()) == SendResult::Sent &&
               browser.receive(message) == ReceiveResult::Message &&
               requests.accept(std::move(message), request) == RpcRequests::Accept::Ok;
    };
    uint64_t id = 0;
    SendResult result = SendResult::Sent;
    while (id < 200 && result != SendResult::QueueFull) {
        ASSERT_TRUE(ask(++id));
        result = requests.answer(browser, id, RpcStatus::Ok, Bytes(50'000));
    }
    ASSERT_EQ(result, SendResult::QueueFull);
    EXPECT_EQ(requests.open(), 1u);
    uint64_t answered = 0;
    while (answered + 1 < id) {
        browser.flush();
        ASSERT_EQ(page.receive(message), ReceiveResult::Message);
        ASSERT_EQ(Reader(message.payload).u64(), ++answered);
    }
    EXPECT_EQ(requests.answer(browser, id, RpcStatus::Ok, {}), SendResult::Sent);
    ASSERT_EQ(page.receive(message), ReceiveResult::Message);
    EXPECT_EQ(Reader(message.payload).u64(), id);
    EXPECT_EQ(requests.open(), 0u);
}

TEST(IpcRpc, BrowserRefusesBadRequestNumbers) {
    RpcRequests requests(2);
    RpcRequests::Request request;
    const auto accept = [&](Bytes payload) {
        Message message;
        message.type = MessageType::Fetch;
        message.payload = std::move(payload);
        return requests.accept(std::move(message), request);
    };
    EXPECT_EQ(accept(Bytes(7)), RpcRequests::Accept::Malformed);
    EXPECT_EQ(accept(Writer().u64(0).payload()), RpcRequests::Accept::Malformed);
    EXPECT_EQ(accept(Writer().u64(5).u8(9).payload()), RpcRequests::Accept::Ok);
    EXPECT_EQ(request.id, 5u);
    EXPECT_EQ(request.body, Bytes{9});
    EXPECT_EQ(accept(Writer().u64(5).payload()), RpcRequests::Accept::RepeatedId);
    EXPECT_EQ(accept(Writer().u64(6).payload()), RpcRequests::Accept::Ok);
    EXPECT_EQ(accept(Writer().u64(7).payload()), RpcRequests::Accept::TooManyOpen);
}

// ---------------------------------------------------------------------------
// Shared memory
// ---------------------------------------------------------------------------

TEST(IpcSharedMemory, SealedAtItsSize) {
    auto browser = SharedMemory::create(100'000);
    ASSERT_TRUE(browser);
    EXPECT_NE(ftruncate(browser->fd(), 10), 0);
    EXPECT_NE(ftruncate(browser->fd(), 200'000), 0);
    EXPECT_NE(fcntl(browser->fd(), F_ADD_SEALS, F_SEAL_WRITE), 0);
    auto page = SharedMemory::map(UniqueFd(dup(browser->fd())), 100'000, SharedMemory::Access::ReadWrite);
    ASSERT_TRUE(page);
    page->data()[99'999] = 42;
    EXPECT_EQ(browser->data()[99'999], 42);
    EXPECT_FALSE(SharedMemory::map(UniqueFd(dup(browser->fd())), 100'001, SharedMemory::Access::ReadWrite));
    EXPECT_FALSE(SharedMemory::map(UniqueFd(dup(browser->fd())), 100'000, SharedMemory::Access::ReadOnly));
    EXPECT_FALSE(SharedMemory::create(0));
    EXPECT_FALSE(SharedMemory::create(kMaxSharedMemory + 1));
}

TEST(IpcSharedMemory, ReadOnlyDataCannotChange) {
    const Bytes data = bytesOf("a font");
    auto browser = SharedMemory::createReadOnly(data);
    ASSERT_TRUE(browser);
    EXPECT_LT(pwrite(browser->fd(), "x", 1, 0), 0);
    EXPECT_EQ(mmap(nullptr, data.size(), PROT_READ | PROT_WRITE, MAP_SHARED, browser->fd(), 0), MAP_FAILED);
    auto page = SharedMemory::map(UniqueFd(dup(browser->fd())), data.size(), SharedMemory::Access::ReadOnly);
    ASSERT_TRUE(page);
    EXPECT_EQ(Bytes(page->data(), page->data() + page->size()), data);
    const UniqueFd unsealed(memfd_create("test", MFD_CLOEXEC));
    ASSERT_EQ(ftruncate(unsealed.get(), 10), 0);
    EXPECT_FALSE(SharedMemory::map(UniqueFd(dup(unsealed.get())), 10, SharedMemory::Access::ReadWrite));
}

// ---------------------------------------------------------------------------
// The launcher
// ---------------------------------------------------------------------------

class IpcLauncher : public ::testing::Test {
protected:
    void SetUp() override {
        program = openOwnProgram();
        ASSERT_TRUE(program);
        ASSERT_TRUE(Channel::makePair(browserEnd, pageEnd));
    }
    UniqueFd program, browserEnd, pageEnd;
};

TEST_F(IpcLauncher, ChildHasOnlyWhatIsListed) {
    // Open without close-on-exec, as a library might do
    const UniqueFd leaked(::open("/etc/passwd", O_RDONLY));
    const UniqueFd far(fcntl(leaked.get(), F_DUPFD, 700));
    ASSERT_TRUE(leaked && far);
    ASSERT_EQ(setenv("ZEPRA_IPC_TEST_SECRET", "secret", 1), 0);
    const auto oldHandler = signal(SIGHUP, SIG_IGN);
    sigset_t blocked, before;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, &before);
    const mode_t oldMask = umask(022);

    LaunchOptions options = childOptions(program, {"inventory", "one", "two words"});
    options.environment = {"LANG=C.UTF-8", "EMPTY="};
    options.descriptors = {{pageEnd.get(), 3}};
    LaunchResult result = launch(options);
    sigset_t after;
    pthread_sigmask(SIG_SETMASK, &before, &after);
    for (int number = 1; number < SIGRTMIN; ++number)
        EXPECT_EQ(sigismember(&after, number), number == SIGUSR1 || sigismember(&before, number) == 1)
            << "launch() changed signal " << number << " of the browser";
    umask(oldMask);
    signal(SIGHUP, oldHandler);
    unsetenv("ZEPRA_IPC_TEST_SECRET");
    ASSERT_EQ(result.error, LaunchError::None) << describe(result.error) << " " << strerror(result.errorNumber);
    pageEnd.reset();

    Channel browser(std::move(browserEnd), kBrowserEvents);
    Message message;
    ASSERT_EQ(receiveWithin(browser, message, 20s), ReceiveResult::Message) << browser.violation();
    const std::string text = Reader(message.payload).string(16'000);
    std::set<std::string> lines;
    size_t descriptors = 0, variables = 0;
    for (size_t at = 0, end; (end = text.find('\n', at)) != std::string::npos; at = end + 1) {
        const std::string line = text.substr(at, end - at);
        lines.insert(line);
        descriptors += line.starts_with("fd ");
        variables += line.starts_with("env ");
    }
    EXPECT_EQ(descriptors, 4u) << text;
    for (const char* expected : {"fd 0 -> /dev/null", "fd 1 -> /dev/null", "fd 2 -> /dev/null", "env LANG=C.UTF-8",
                                 "env EMPTY=", "arg one", "arg two words", "SigBlk:\t0000000000000000",
                                 "SigIgn:\t0000000000000000", "death 9", "folder /", "core 0 0", "session own",
                                 "Umask:\t0077"})
        EXPECT_TRUE(lines.contains(expected)) << expected << "\nin\n" << text;
    EXPECT_NE(text.find("fd 3 -> socket:"), std::string::npos) << text;
    EXPECT_EQ(variables, 2u) << text;
    const auto status = result.process.waitFor(20s);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->known && !status->signaled && status->code == 0);
}

TEST_F(IpcLauncher, TargetsMayUseTheNumbersOfSources) {
    // The page's end sits at 3 or wherever; put the program and a decoy on
    // the numbers the child wants
    const int source = pageEnd.get();
    LaunchOptions options = childOptions(program, {"inventory"});
    options.descriptors = {{source, 3}, {program.get(), source == 3 ? 4 : source}, {source, program.get()}};
    if (program.get() == 3 || program.get() == source) options.descriptors.pop_back();
    LaunchResult result = launch(options);
    ASSERT_EQ(result.error, LaunchError::None) << describe(result.error) << " " << strerror(result.errorNumber);
    Channel browser(std::move(browserEnd), kBrowserEvents);
    Message message;
    ASSERT_EQ(receiveWithin(browser, message, 20s), ReceiveResult::Message);
    EXPECT_NE(Reader(message.payload).string(16'000).find("fd 3 -> socket:"), std::string::npos);
}

TEST_F(IpcLauncher, ReportsHowTheProgramEnded) {
    LaunchResult exits = launch(childOptions(program, {"exit"}));
    ASSERT_EQ(exits.error, LaunchError::None);
    auto status = exits.process.waitFor(20s);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->known && !status->signaled);
    EXPECT_EQ(status->code, 7);
    EXPECT_FALSE(exits.process.open());
    EXPECT_TRUE(exits.process.tryReap()) << "the status is kept";

    LaunchResult slow = launch(childOptions(program, {"exit"}));
    ASSERT_EQ(slow.error, LaunchError::None);
    EXPECT_TRUE(slow.process.waitFor(std::chrono::milliseconds::max())) << "a wait without a limit";

    LaunchResult signaled = launch(childOptions(program, {"signal"}));
    ASSERT_EQ(signaled.error, LaunchError::None);
    status = signaled.process.waitFor(20s);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->signaled);
    EXPECT_EQ(status->code, SIGTERM);
}

TEST_F(IpcLauncher, FailuresAreNamed) {
    EXPECT_EQ(launch({}).error, LaunchError::BadOptions);
    LaunchOptions options = childOptions(program, {"exit"});
    options.descriptors = {{0, 5}, {1, 5}};
    EXPECT_EQ(launch(options).error, LaunchError::BadOptions);
    options.descriptors = {{0, 256}};
    EXPECT_EQ(launch(options).error, LaunchError::BadOptions);
    options.descriptors = {};
    options.environment = {std::string("A=\0B", 4)};
    EXPECT_EQ(launch(options).error, LaunchError::BadOptions);

    options.environment = {};
    options.descriptors = {{999, 5}};
    LaunchResult result = launch(options);
    EXPECT_EQ(result.error, LaunchError::Descriptors);
    EXPECT_EQ(result.errorNumber, EBADF);
    EXPECT_FALSE(result.process.open());

    const UniqueFd notAProgram = openProgram("/etc/passwd");
    result = launch(childOptions(notAProgram, {"exit"}));
    EXPECT_EQ(result.error, LaunchError::Exec);
    EXPECT_EQ(result.errorNumber, EACCES);

    // The kernel would kill the child as soon as this thread ended
    std::thread([&] { EXPECT_EQ(launch(childOptions(program, {"exit"})).error, LaunchError::NotMainThread); }).join();
    EXPECT_EQ(waitpid(-1, nullptr, WNOHANG), -1) << "no failed launch leaves a zombie";
    EXPECT_EQ(errno, ECHILD);
}

TEST_F(IpcLauncher, AStoppedChildDoesNotBlockTheBrowser) {
    LaunchOptions options = childOptions(program, {"sleep"});
    options.descriptors = {{pageEnd.get(), 3}};
    pid_t pid = -1;
    {
        LaunchResult result = launch(options);
        ASSERT_EQ(result.error, LaunchError::None);
        pageEnd.reset();
        pid = result.process.pid();
        Channel browser(std::move(browserEnd), kBrowserEvents);
        Message message;
        ASSERT_EQ(receiveWithin(browser, message, 20s), ReceiveResult::Message);
        ASSERT_EQ(::kill(pid, SIGSTOP), 0);
        const auto start = std::chrono::steady_clock::now();
        SendResult sent = SendResult::Sent;
        for (int i = 0; i < 1000 && sent != SendResult::QueueFull; ++i)
            sent = browser.send(MessageType::Commit, Bytes(50'000));
        EXPECT_EQ(sent, SendResult::QueueFull);
        EXPECT_FALSE(result.process.tryReap());
        EXPECT_FALSE(result.process.waitFor(10ms));
        EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    }   // destroyed while stopped: killed and collected
    for (int i = 0; i < 100 && reapAbandoned() > 0; ++i) std::this_thread::sleep_for(50ms);
    EXPECT_EQ(reapAbandoned(), 0u);
    EXPECT_EQ(waitpid(pid, nullptr, WNOHANG), -1);
    EXPECT_EQ(errno, ECHILD);
}

TEST_F(IpcLauncher, AProcessThatDoesNotEndAtOnceIsCollectedLater) {
    // The kernel keeps a killed process for its tracer, so its parent cannot
    // collect it until the tracer is gone
    Ends second;
    LaunchOptions options = childOptions(program, {"trace"});
    options.descriptors = {{second.second.get(), 3}};
    LaunchResult tracer;
    Channel fromTracer(std::move(second.first), kBrowserEvents);
    Message message;
    pid_t pid = -1;
    {
        LaunchOptions slow = childOptions(program, {"traceable"});
        slow.descriptors = {{pageEnd.get(), 3}};
        LaunchResult result = launch(slow);
        ASSERT_EQ(result.error, LaunchError::None);
        pid = result.process.pid();
        Channel browser(std::move(browserEnd), kBrowserEvents);
        ASSERT_EQ(receiveWithin(browser, message, 20s), ReceiveResult::Message);
        options.arguments.push_back(std::to_string(pid));
        tracer = launch(options);
        ASSERT_EQ(tracer.error, LaunchError::None);
        second.second.reset();
        if (receiveWithin(fromTracer, message, 20s) != ReceiveResult::Message)
            GTEST_SKIP() << "this system does not let one process trace another";
    }
    EXPECT_EQ(reapAbandoned(), 1u);
    tracer.process.kill();
    ASSERT_TRUE(tracer.process.waitFor(20s));
    for (int i = 0; i < 100 && reapAbandoned() > 0; ++i) std::this_thread::sleep_for(50ms);
    EXPECT_EQ(reapAbandoned(), 0u);
    EXPECT_EQ(waitpid(pid, nullptr, WNOHANG), -1);
    EXPECT_EQ(errno, ECHILD);
}

TEST_F(IpcLauncher, RunsTheSameProgramAfterItsFileWasReplaced) {
    const auto own = std::filesystem::read_symlink("/proc/self/exe");
    std::string folder = (own.parent_path() / "ipc-replaced-XXXXXX").string();   // here programs may run
    ASSERT_TRUE(mkdtemp(folder.data()));
    const std::string copy = folder + "/program", update = folder + "/update";
    std::filesystem::copy_file(own, copy);
    std::ofstream(update) << "not a program";
    LaunchResult result = launch(childOptions(openProgram(copy), {"replaced", update, copy}));
    EXPECT_EQ(result.error, LaunchError::None) << describe(result.error) << " " << strerror(result.errorNumber);
    const auto status = result.process.waitFor(60s);
    std::filesystem::remove_all(folder);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->known && !status->signaled && status->code == 0) << status->code;
}

TEST_F(IpcLauncher, DoesNotWaitForAForkInAnotherThread) {
    // Such a process copies every descriptor of this one, close-on-exec or not
    std::atomic<bool> stop{false};
    std::vector<pid_t> forked;
    std::thread other([&] {
        while (!stop && forked.size() < 300) {
            const pid_t pid = fork();
            if (pid == 0) {
                std::this_thread::sleep_for(5s);
                _exit(0);
            }
            if (pid > 0) forked.push_back(pid);
            std::this_thread::sleep_for(300us);
        }
    });
    auto slowest = 0ms;
    for (int i = 0; i < 50 && slowest < 2s; ++i) {
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(launch(childOptions(program, {"exit"})).error, LaunchError::None);
        slowest = std::max(slowest, std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - start));
    }
    stop = true;
    other.join();
    for (pid_t pid : forked) {
        ::kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
    }
    EXPECT_FALSE(forked.empty());
    EXPECT_LT(slowest, 2s);
}

TEST_F(IpcLauncher, ReapingWorksWhenChildSignalsAreIgnored) {
    const auto before = signal(SIGCHLD, SIG_IGN);
    LaunchResult result = launch(childOptions(program, {"exit"}));
    ASSERT_EQ(result.error, LaunchError::None);
    const auto status = result.process.waitFor(20s);
    signal(SIGCHLD, before);
    ASSERT_TRUE(status);
    EXPECT_FALSE(status->known);
    EXPECT_FALSE(result.process.open());
}

TEST_F(IpcLauncher, ChildDiesWithTheBrowser) {
    int ends[2];
    ASSERT_EQ(pipe2(ends, O_CLOEXEC), 0);
    const UniqueFd reading(ends[0]);
    UniqueFd writing(ends[1]);
    LaunchOptions options = childOptions(program, {"middle"});
    options.descriptors = {{pageEnd.get(), 3}, {writing.get(), 4}};
    LaunchResult middle = launch(options);
    ASSERT_EQ(middle.error, LaunchError::None);
    writing.reset();
    pageEnd.reset();
    // Both use the socket with sequence 1, so read the packets without a Channel
    for (int ready = 0; ready < 2; ++ready) {
        pollfd wait{browserEnd.get(), POLLIN, 0};
        ASSERT_EQ(::poll(&wait, 1, 20'000), 1);
        char packet[100];
        ASSERT_GT(::recv(browserEnd.get(), packet, sizeof packet, 0), 0) << "the middle process or its child failed";
    }
    // Only the lowest process holds the pipe now: it ends when that one does
    pollfd wait{reading.get(), POLLIN, 0};
    ASSERT_EQ(::poll(&wait, 1, 100), 0) << "alive while its parent lives";
    middle.process.kill();
    ASSERT_EQ(::poll(&wait, 1, 20'000), 1);
    EXPECT_TRUE(wait.revents & POLLHUP);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--child") _exit(runChild(argc, argv));
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
