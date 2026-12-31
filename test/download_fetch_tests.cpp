// The download engine over the real HTTP client, with a server on 127.0.0.1:
// files that come whole although a range was asked for go to disk as they arrive.
#include <gtest/gtest.h>

#include "download_fetch.hpp"
#include "http_client.hpp"
#include "http_response_reader.hpp"

#include <algorithm>
#include <string>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace ZepraBrowser;
using Clock = std::chrono::steady_clock;

namespace {

constexpr size_t kMiB = 1024 * 1024;

/// The bytes of every test file from `at` on
std::string fileBytes(size_t at, size_t size) {
    std::string s(size, '\0');
    for (size_t i = 0; i < size; ++i) s[i] = (char)((at + i) * 31 + ((at + i) >> 12));
    return s;
}

#if defined(__SANITIZE_ADDRESS__)
#define ZEPRA_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ZEPRA_TEST_ASAN 1
#endif
#endif

/// Memory of this process in use now, in bytes; 0 where it is not known
/// (AddressSanitizer keeps freed memory for a while)
size_t residentBytes() {
#if defined(__linux__) && !defined(ZEPRA_TEST_ASAN)
    size_t pages = 0, resident = 0;
    std::ifstream("/proc/self/statm") >> pages >> resident;
    return resident * (size_t)sysconf(_SC_PAGESIZE);
#else
    return 0;
#endif
}

class Server {
public:
    struct Client {
        int fd;
        const std::atomic<bool>& stop;
        std::string path, range;
        /// False: the client is gone, or the test is over
        bool send(const std::string& bytes) {
            for (size_t at = 0; at < bytes.size();) {
                if (stop) return false;
                pollfd pfd = {fd, POLLOUT, 0};
                if (poll(&pfd, 1, 20) <= 0) continue;
                const long n = ::send(fd, bytes.data() + at, bytes.size() - at, 0);
                if (n <= 0) return false;
                at += (size_t)n;
            }
            return true;
        }
        void waitForEnd() {
            char byte;
            while (!stop) {
                pollfd pfd = {fd, POLLIN, 0};
                if (poll(&pfd, 1, 20) > 0 && recv(fd, &byte, 1, 0) <= 0) return;
            }
        }
    };

    explicit Server(std::function<void(Client&)> serve) : serve_(std::move(serve)) {
        signal(SIGPIPE, SIG_IGN);
        listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        if (bind(listenFd_, (sockaddr*)&addr, len) != 0 || listen(listenFd_, 16) != 0) return;
        getsockname(listenFd_, (sockaddr*)&addr, &len);
        url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port));
        thread_ = std::thread([this] {
            while (!stop_) {
                pollfd pfd = {listenFd_, POLLIN, 0};
                if (poll(&pfd, 1, 20) <= 0) continue;
                const int fd = accept(listenFd_, nullptr, nullptr);
                if (fd >= 0) clients_.emplace_back([this, fd] { talk(fd); });
            }
        });
    }
    ~Server() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        for (std::thread& c : clients_) c.join();
        close(listenFd_);
    }
    std::string url;

private:
    void talk(int fd) {
        Client client{fd, stop_, "", ""};
        std::string head;
        char byte;
        while (head.find("\r\n\r\n") == std::string::npos && recv(fd, &byte, 1, 0) == 1) head += byte;
        const size_t path = head.find(' ') + 1;
        client.path = head.substr(path, head.find(' ', path) - path);
        const size_t range = head.find("Range: bytes=");
        if (range != std::string::npos) client.range = head.substr(range + 13, head.find("\r\n", range) - range - 13);
        serve_(client);
        close(fd);
    }
    const std::function<void(Client&)> serve_;
    std::atomic<bool> stop_{false};
    int listenFd_ = -1;
    std::vector<std::thread> clients_;
    std::thread thread_;
};

const std::string kOk = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/octet-stream\r\n";

struct Download {
    fs::path dir;
    Downloads::Manager manager;
    explicit Download(int connections = 1) {
        static std::atomic<int> n{0};
        dir = fs::temp_directory_path() / ("zepra_dl_" + std::to_string(::getpid()) + "_" + std::to_string(n++));
        fs::create_directories(dir);
        manager.setDownloadDir(dir.string());
        manager.setConnections(connections);
        manager.setFetcher([](const std::string& url, int64_t from, int64_t to, const Downloads::Receiver& receiver) {
            return Downloads::fetchOverHttp(url, from, to, receiver, "");
        });
    }
    ~Download() {
        for (const auto& d : manager.list()) manager.cancel(d.id);
        manager.waitIdle(10000);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    Downloads::Info info() const { return manager.list().at(0); }
    bool empty() const { return fs::is_empty(dir); }
    /// Whether the file is what the server's fileBytes() make
    bool isRight(const std::string& name, size_t size) const {
        std::ifstream in(dir / name, std::ios::binary);
        std::string block(kMiB, '\0');
        size_t at = 0;
        while (in.read(block.data(), (std::streamsize)block.size()) || in.gcount() > 0) {
            const size_t got = (size_t)in.gcount();
            if (block.compare(0, got, fileBytes(at, got)) != 0) return false;
            at += got;
        }
        return at == size;
    }
};

bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = 10s) {
    for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(2ms)) {
        if (done()) return true;
    }
    return false;
}

}  // namespace

TEST(DownloadToDisk, AWholeFileInPlaceOfARangeIsNotHeldInMemory) {
    constexpr size_t kSize = 256 * kMiB;
    for (const bool chunked : {false, true}) {
        std::atomic<size_t> most{0};
        std::atomic<int> requests{0};
        Server server([&](Server::Client& client) {
            ++requests;
            client.send(kOk + (chunked ? "Transfer-Encoding: chunked\r\n\r\n"
                                       : "Content-Length: " + std::to_string(kSize) + "\r\n\r\n"));
            for (size_t at = 0; at < kSize; at += kMiB) {
                const std::string part = fileBytes(at, kMiB);
                if (!client.send(chunked ? "100000\r\n" + part + "\r\n" : part)) return;
                most = std::max(most.load(), residentBytes());
            }
            if (chunked) client.send("0\r\n\r\n");
        });
        Download download(4);
        const size_t before = residentBytes();
        download.manager.start(server.url + "/big.bin");
        ASSERT_TRUE(until([&] { return download.info().received > 0; }));
        const auto mid = download.info();
        EXPECT_EQ(mid.total, chunked ? -1 : (int64_t)kSize);
        EXPECT_EQ(mid.filename, "big.bin");
        EXPECT_TRUE(fs::exists(download.dir / "big.bin.part"));
        ASSERT_TRUE(download.manager.waitIdle(120000));
        const auto info = download.info();
        EXPECT_EQ(info.state, Downloads::State::Completed) << info.error;
        EXPECT_EQ(info.received, (int64_t)kSize);
        EXPECT_EQ(info.total, (int64_t)kSize);
        EXPECT_EQ(info.connections, 1);
        EXPECT_EQ(requests, 1);
        EXPECT_TRUE(download.isRight("big.bin", kSize));
        if (before) {
            EXPECT_LT(most, before + 32 * kMiB) << (chunked ? "chunked" : "with a length");
        }
    }
}

TEST(DownloadToDisk, CancelInTheMiddle) {
    for (const bool silent : {false, true}) {
        std::atomic<bool> gone{false};
        Server server([&](Server::Client& client) {
            client.send(kOk + "Content-Length: 6000000000\r\n\r\n");
            const std::string part = fileBytes(0, kMiB);
            for (int i = 0; silent ? i < 3 : client.send(part); ++i) {
                if (silent) client.send(part);
            }
            if (silent) client.waitForEnd();
            gone = true;
        });
        Download download;
        const int id = download.manager.start(server.url + "/big.iso");
        ASSERT_TRUE(until([&] { return download.info().received > 0; }));
        EXPECT_GT(download.info().progress(), 0);
        if (silent) std::this_thread::sleep_for(100ms);
        const auto start = Clock::now();
        download.manager.cancel(id);
        ASSERT_TRUE(download.manager.waitIdle(5000));
        EXPECT_LT(Clock::now() - start, 2s);
        EXPECT_EQ(download.info().state, Downloads::State::Cancelled);
        EXPECT_TRUE(download.empty());
        EXPECT_TRUE(until([&] { return gone.load(); })) << "the connection stayed open";
    }
}

TEST(DownloadToDisk, CancelBeforeTheServerAnswers) {
    Server server([](Server::Client& client) { client.waitForEnd(); });
    Download download;
    const int id = download.manager.start(server.url + "/slow.bin");
    std::this_thread::sleep_for(50ms);
    download.manager.cancel(id);
    ASSERT_TRUE(download.manager.waitIdle(3000));
    EXPECT_EQ(download.info().state, Downloads::State::Cancelled);
}

TEST(DownloadToDisk, AFileThatEndsEarlyIsNotComplete) {
    for (const std::string framing : {"Content-Length: 3000000\r\n\r\n", "Transfer-Encoding: chunked\r\n\r\n2dc6c0\r\n"}) {
        Server server([&](Server::Client& client) { client.send(kOk + framing + fileBytes(0, kMiB)); });
        Download download;
        download.manager.start(server.url + "/cut.bin");
        ASSERT_TRUE(download.manager.waitIdle(10000));
        EXPECT_EQ(download.info().state, Downloads::State::Failed);
        EXPECT_EQ(download.info().error, "The connection was lost");
        EXPECT_TRUE(download.empty());
    }
}

TEST(DownloadToDisk, WithoutALengthTheFileEndsWithTheConnection) {
    Server server([](Server::Client& client) { client.send(kOk + "\r\n" + fileBytes(0, 3 * kMiB)); });
    Download download;
    download.manager.start(server.url + "/open.bin");
    ASSERT_TRUE(download.manager.waitIdle(10000));
    EXPECT_EQ(download.info().state, Downloads::State::Completed) << download.info().error;
    EXPECT_TRUE(download.isRight("open.bin", 3 * kMiB));
}

TEST(DownloadToDisk, TheNameIsOfTheAnswerAfterRedirects) {
    Server server([](Server::Client& client) {
        if (client.path == "/from") {
            client.send("HTTP/1.1 302 Found\r\nConnection: close\r\nLocation: /to/plain.bin\r\n"
                        "Content-Disposition: attachment; filename=wrong.bin\r\nContent-Length: 4\r\n\r\ngone");
        } else if (client.path == "/named") {
            client.send(kOk + "content-disposition: attachment; filename=\"right.bin\"\r\nContent-Length: 0\r\n\r\n");
        } else {
            client.send(kOk + "Content-Length: 1000\r\n\r\n" + fileBytes(0, 1000));
        }
    });
    Download download;
    download.manager.start(server.url + "/from");
    ASSERT_TRUE(download.manager.waitIdle(10000));
    EXPECT_EQ(download.info().state, Downloads::State::Completed) << download.info().error;
    EXPECT_TRUE(download.isRight("plain.bin", 1000));
    download.manager.start(server.url + "/named");   // an empty file
    ASSERT_TRUE(download.manager.waitIdle(10000));
    EXPECT_EQ(download.info().state, Downloads::State::Completed) << download.info().error;
    EXPECT_TRUE(download.isRight("right.bin", 0));
}

// Ranges as before, on one connection and on several; a server that stops
// taking them halfway, or answers with an endless page, fails the download
TEST(DownloadToDisk, RangesAndAnswersThatAreTooLong) {
    constexpr size_t kSize = 9 * kMiB + 5;
    for (const int connections : {1, 4}) {
        Server server([&](Server::Client& client) {
            const size_t from = std::strtoull(client.range.c_str(), nullptr, 10);
            const size_t to = std::min(kSize - 1, (size_t)std::strtoull(client.range.c_str() + client.range.find('-') + 1, nullptr, 10));
            const std::string part = fileBytes(from, to - from + 1);
            const std::string head = "HTTP/1.1 206 Partial Content\r\nConnection: close\r\nContent-Range: bytes " +
                                     std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(kSize) + "\r\n";
            if (client.path == "/missing.bin") {
                client.send("HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n");
            } else if (client.path == "/changes.bin" && from > 0) {
                client.send(kOk + "\r\n");
            } else if (client.path == "/toomuch.bin" && from > 0) {
                client.send(head + "\r\n");
            } else {
                client.send(head + "Content-Length: " + std::to_string(part.size()) + "\r\n\r\n" + part);
                return;
            }
            while (client.send(part)) {}
        });
        for (const auto& [name, error] : std::vector<std::pair<std::string, std::string>>{
                 {"good.bin", ""}, {"missing.bin", "Server answered 404"}, {"changes.bin", "Server answered 200"},
                 {"toomuch.bin", "Server sent more than was asked for"}}) {
            Download download(connections);
            download.manager.start(server.url + "/" + name);
            ASSERT_TRUE(download.manager.waitIdle(20000)) << name;
            const auto info = download.info();
            EXPECT_EQ(info.error, error) << name;
            EXPECT_EQ(info.state, error.empty() ? Downloads::State::Completed : Downloads::State::Failed) << name;
            if (error.empty()) EXPECT_TRUE(download.isRight(name, kSize));
            else EXPECT_TRUE(download.empty()) << name;
        }
    }
}

TEST(DownloadToDisk, AnAnswerNobodyTakesIsHeldUpToALimit) {
    Server server([](Server::Client& client) {
        client.send(kOk + "\r\n");
        if (client.path == "/small") client.send("{}");
        else while (client.send(std::string(kMiB, 'x'))) {}
    });
    auto answer = Downloads::fetchOverHttp(server.url + "/small", -1, -1, {}, "");
    EXPECT_EQ(answer.status, 200);
    EXPECT_EQ(answer.body, "{}");
    answer = Downloads::fetchOverHttp(server.url + "/endless", -1, -1, {}, "");
    EXPECT_EQ(answer.status, 0);
    EXPECT_FALSE(answer.error.empty());
    EXPECT_TRUE(answer.body.empty());
}

TEST(DownloadToDisk, AFolderThatCannotBeWrittenFailsTheDownload) {
    Server server([](Server::Client& client) {
        client.send(kOk + "Content-Length: 6000000000\r\n\r\n");
        while (client.send(std::string(kMiB, 'x'))) {}
    });
    Download download;
    download.manager.setDownloadDir("/dev/null/nowhere");
    download.manager.start(server.url + "/full.bin");
    ASSERT_TRUE(download.manager.waitIdle(5000));
    EXPECT_EQ(download.info().state, Downloads::State::Failed);
    EXPECT_NE(download.info().error.find("Cannot write to"), std::string::npos);
}
#endif  // !_WIN32

// NXNet: a body goes to its receiver without its framing, and what does not
// want one stays in the response
TEST(HttpBodySink, TheReceiverGetsTheBodyWithoutItsFraming) {
    using namespace Zepra::Networking;
    const std::string head = "HTTP/1.1 200 OK\r\n";
    for (const std::string wire : {head + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n4;x=1\r\ndefg\r\n0\r\nT: 1\r\n\r\n",
                                   head + "Content-Length: 7\r\n\r\nabcdefg", head + "\r\nabcdefg"}) {
        for (const int takes : {0, 1, 2}) {   // nothing; all; stops at once
            size_t at = 0;
            const HttpReadFn read = [&](char* buf, size_t len) -> long {
                const size_t n = std::min({len, wire.size() - at, (size_t)5});
                wire.copy(buf, n, at);
                at += n;
                return (long)n;
            };
            std::string got;
            int asked = 0;
            HttpWireResponse out;
            ASSERT_TRUE(readHttpResponse(read, false, out, {}, [&]() -> HttpBodyFn {
                ++asked;
                if (takes == 0) return {};
                return [&](const uint8_t* data, size_t size) {
                    got.append(reinterpret_cast<const char*>(data), size);
                    return takes == 1;
                };
            }));
            EXPECT_EQ(asked, 1);
            EXPECT_EQ(std::string(out.body.begin(), out.body.end()), takes == 0 ? "abcdefg" : "");
            EXPECT_EQ(out.complete, takes != 2);
            EXPECT_EQ(out.stopped, takes == 2);
            if (takes == 1) EXPECT_EQ(got, "abcdefg");
            if (takes == 2) EXPECT_LT(got.size(), 7u);
        }
    }
}
