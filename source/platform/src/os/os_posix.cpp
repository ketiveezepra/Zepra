// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// zepra::os on Linux and macOS. One of os_posix.cpp / os_neolyx.cpp is built.

#include "zepra/os/os.h"

#if !ZEPRA_OS_POSIX
#error "os_posix.cpp is only for Linux and macOS builds"
#endif

#include "zepra/os/fs.h"
#include "zepra/os/log.h"
#include "zepra/os/memory.h"
#include "zepra/os/net.h"
#include "zepra/os/paths.h"
#include "zepra/os/random.h"
#include "zepra/os/time.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#if ZEPRA_OS_LINUX
#include <sys/random.h>
#include <sys/sysinfo.h>
#endif
#if ZEPRA_OS_MACOS
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace zepra::os {

// ---------------------------------------------------------------- files

namespace {
std::string str(std::string_view v) { return std::string(v); }
}

bool exists(std::string_view path) {
    struct stat st;
    return ::stat(str(path).c_str(), &st) == 0;
}

bool isDir(std::string_view path) {
    struct stat st;
    return ::stat(str(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool createDirectories(std::string_view path) {
    if (path.empty()) return false;
    std::string p(path);
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            std::string part = p.substr(0, i);
            if (::mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) return false;
        }
    }
    return isDir(path);
}

bool remove(std::string_view path) {
    std::string p(path);
    if (isDir(path)) return ::rmdir(p.c_str()) == 0;
    return ::unlink(p.c_str()) == 0;
}

bool rename(std::string_view from, std::string_view to) {
    return ::rename(str(from).c_str(), str(to).c_str()) == 0;
}

int64_t fileSize(std::string_view path) {
    struct stat st;
    if (::stat(str(path).c_str(), &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
}

bool listDir(std::string_view path, const std::function<void(const DirEntry&)>& fn) {
    std::string base(path);
    DIR* d = ::opendir(base.c_str());
    if (!d) return false;
    while (struct dirent* e = ::readdir(d)) {
        if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
        DirEntry entry;
        entry.name = e->d_name;
        struct stat st;
        if (::stat(joinPath(base, entry.name).c_str(), &st) == 0) {
            entry.isDir = S_ISDIR(st.st_mode);
            entry.size = entry.isDir ? 0 : static_cast<int64_t>(st.st_size);
        } else {
            entry.size = -1;
        }
        fn(entry);
    }
    ::closedir(d);
    return true;
}

bool readFile(std::string_view path, std::string& out) {
    out.clear();
    int fd = ::open(str(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[16384];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { ::close(fd); return false; }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
}

bool writeFileAtomic(std::string_view path, std::string_view data) {
    std::string tmp = str(path) + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < data.size()) {
        ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
        done += static_cast<size_t>(n);
    }
    bool ok = ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    if (!ok || ::rename(tmp.c_str(), str(path).c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- paths

namespace {
std::string homeDir() {
    const char* h = std::getenv("HOME");
    return (h && *h) ? std::string(h) : std::string("/tmp");
}
std::string envDir(const char* name, const char* fallbackUnderHome) {
    const char* v = std::getenv(name);
    if (v && *v == '/') return v;
    return joinPath(homeDir(), fallbackUnderHome);
}
}

std::string profileDir() {
    if (auto* o = detail::overrideFor(PathKind::Profile)) return *o;
#if ZEPRA_OS_MACOS
    return joinPath(homeDir(), "Library/Application Support/Zepra");
#else
    return joinPath(envDir("XDG_CONFIG_HOME", ".config"), "zepra");
#endif
}

std::string cacheDir() {
    if (auto* o = detail::overrideFor(PathKind::Cache)) return *o;
#if ZEPRA_OS_MACOS
    return joinPath(homeDir(), "Library/Caches/Zepra");
#else
    return joinPath(envDir("XDG_CACHE_HOME", ".cache"), "zepra");
#endif
}

std::string downloadsDir() {
    if (auto* o = detail::overrideFor(PathKind::Downloads)) return *o;
    return joinPath(homeDir(), "Downloads");
}

std::vector<std::string> fontDirs() {
    std::vector<std::string> dirs;
    if (auto* o = detail::overrideFor(PathKind::FontDir)) dirs.push_back(*o);
#if ZEPRA_OS_MACOS
    dirs.push_back("/System/Library/Fonts");
    dirs.push_back("/Library/Fonts");
    dirs.push_back(joinPath(homeDir(), "Library/Fonts"));
#else
    dirs.push_back(joinPath(homeDir(), ".local/share/fonts"));
    dirs.push_back(joinPath(homeDir(), ".fonts"));
    dirs.push_back("/usr/local/share/fonts");
    dirs.push_back("/usr/share/fonts");
#endif
    return dirs;
}

// ---------------------------------------------------------------- time

uint64_t monotonicNs() {
    struct timespec ts;
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t monotonicMs() { return monotonicNs() / 1000000ull; }

int64_t unixSeconds() { return static_cast<int64_t>(::time(nullptr)); }

void sleepMs(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// ---------------------------------------------------------------- random

bool randomBytes(void* out, size_t size) {
    uint8_t* p = static_cast<uint8_t*>(out);
#if ZEPRA_OS_LINUX
    while (size > 0) {
        ssize_t n = ::getrandom(p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= static_cast<size_t>(n);
    }
    return true;
#else
    ::arc4random_buf(p, size);
    return true;
#endif
}

bool hasSecureRandom() { return true; }

// ---------------------------------------------------------------- memory

size_t pageSize() {
    static const size_t size = [] {
        long v = ::sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<size_t>(v) : static_cast<size_t>(4096);
    }();
    return size;
}

namespace {
size_t roundUp(size_t n) { size_t p = pageSize(); return (n + p - 1) / p * p; }
}

void* reservePages(size_t size) {
    if (size == 0) return nullptr;
    void* p = ::mmap(nullptr, roundUp(size), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

void releasePages(void* p, size_t size) {
    if (p && size) ::munmap(p, roundUp(size));
}

bool protectExec(void* p, size_t size) {
    return p && ::mprotect(p, roundUp(size), PROT_READ | PROT_EXEC) == 0;
}

MemoryInfo memoryInfo() {
    MemoryInfo info;
#if ZEPRA_OS_LINUX
    struct sysinfo si;
    if (::sysinfo(&si) == 0) {
        info.totalBytes = static_cast<uint64_t>(si.totalram) * si.mem_unit;
        info.availableBytes = static_cast<uint64_t>(si.freeram + si.bufferram) * si.mem_unit;
    }
    std::string statm;
    if (readFile("/proc/self/statm", statm)) {
        unsigned long long pages = 0, resident = 0;
        if (std::sscanf(statm.c_str(), "%llu %llu", &pages, &resident) == 2) {
            info.processBytes = resident * pageSize();
        }
    }
#elif ZEPRA_OS_MACOS
    uint64_t mem = 0;
    size_t len = sizeof(mem);
    if (::sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0) info.totalBytes = mem;
    mach_task_basic_info_data_t ti;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&ti), &count) == KERN_SUCCESS) {
        info.processBytes = ti.resident_size;
    }
#endif
    if (info.totalBytes && info.availableBytes) {
        uint64_t freePct = info.availableBytes * 100 / info.totalBytes;
        info.pressure = freePct < 5 ? MemoryInfo::Pressure::Critical
                      : freePct < 15 ? MemoryInfo::Pressure::Warn
                                     : MemoryInfo::Pressure::Normal;
    }
    return info;
}

bool stackBounds(uintptr_t& low, uintptr_t& high) {
#if ZEPRA_OS_LINUX
    pthread_attr_t attr;
    if (::pthread_getattr_np(::pthread_self(), &attr) != 0) return false;
    void* addr = nullptr;
    size_t size = 0;
    bool ok = ::pthread_attr_getstack(&attr, &addr, &size) == 0;
    ::pthread_attr_destroy(&attr);
    if (!ok) return false;
    low = reinterpret_cast<uintptr_t>(addr);
    high = low + size;
    return true;
#else
    void* top = ::pthread_get_stackaddr_np(::pthread_self());
    size_t size = ::pthread_get_stacksize_np(::pthread_self());
    high = reinterpret_cast<uintptr_t>(top);
    low = high - size;
    return true;
#endif
}

// ---------------------------------------------------------------- log

void logLine(std::string_view line) {
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fputc('\n', stderr);
}

void printLine(std::string_view line) {
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void installCrashHandler(void (*onCrash)(int)) {
    if (!onCrash) return;
    for (int sig : {SIGSEGV, SIGABRT, SIGFPE, SIGILL, SIGBUS}) ::signal(sig, onCrash);
}

// ---------------------------------------------------------------- net

Socket tcpConnect(const Ipv4& addr, uint16_t port, int timeoutMs, std::string* error) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (error) *error = std::strerror(errno);
        return kNoSocket;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    std::memcpy(&sa.sin_addr, addr.b, 4);
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    if (rc != 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        rc = ::poll(&p, 1, timeoutMs < 0 ? -1 : timeoutMs);
        if (rc == 1) {
            int err = 0;
            socklen_t len = sizeof(err);
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
            rc = err == 0 ? 0 : -1;
            errno = err;
        } else {
            if (rc == 0) errno = ETIMEDOUT;
            rc = -1;
        }
    }
    if (rc != 0) {
        if (error) *error = std::strerror(errno);
        ::close(fd);
        return kNoSocket;
    }
    ::fcntl(fd, F_SETFL, flags);
    return fd;
}

long send(Socket s, const void* data, size_t size) {
#ifdef MSG_NOSIGNAL
    return ::send(static_cast<int>(s), data, size, MSG_NOSIGNAL);
#else
    return ::send(static_cast<int>(s), data, size, 0);
#endif
}

long recv(Socket s, void* data, size_t size) {
    ssize_t n = ::recv(static_cast<int>(s), data, size, MSG_DONTWAIT);
    if (n >= 0) return n;
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? -2 : -1;
}

void close(Socket s) {
    if (s >= 0) ::close(static_cast<int>(s));
}

int waitReadable(Socket s, int timeoutMs) {
    pollfd p{static_cast<int>(s), POLLIN, 0};
    int rc = ::poll(&p, 1, timeoutMs);
    return rc < 0 ? -1 : (rc > 0 ? 1 : 0);
}

bool resolve(const std::string& host, std::vector<Ipv4>& out, int timeoutMs) {
    (void)timeoutMs;  // getaddrinfo has no timeout
    out.clear();
    Ipv4 lit;
    if (parseIpv4(host, lit)) {
        out.push_back(lit);
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) return false;
    for (addrinfo* a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET) continue;
        Ipv4 ip;
        std::memcpy(ip.b, &reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr, 4);
        out.push_back(ip);
    }
    ::freeaddrinfo(res);
    return !out.empty();
}

std::vector<Ipv4> dnsServers() {
    std::vector<Ipv4> servers;
    std::string conf;
    if (!readFile("/etc/resolv.conf", conf)) return servers;
    size_t pos = 0;
    while (pos < conf.size()) {
        size_t eol = conf.find('\n', pos);
        if (eol == std::string::npos) eol = conf.size();
        std::string line = conf.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.rfind("nameserver", 0) != 0) continue;
        size_t a = line.find_first_not_of(" \t", 10);
        if (a == std::string::npos) continue;
        size_t b = line.find_first_of(" \t\r", a);
        Ipv4 ip;
        if (parseIpv4(line.substr(a, b == std::string::npos ? std::string::npos : b - a), ip)) {
            servers.push_back(ip);
        }
    }
    return servers;
}

} // namespace zepra::os
