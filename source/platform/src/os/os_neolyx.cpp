// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// zepra::os on NeolyxOS. Built only with ZEPRA_TARGET_NEOLYXOS; one of
// os_posix.cpp / os_neolyx.cpp is built.
//
// Only the SDK's <nx/sys.h> is used: no POSIX headers exist there. What the
// kernel cannot do yet is reported honestly (randomBytes false, protectExec
// false) instead of being faked. Syscall behaviour follows the SDK header
// (sdk/libc/include/nx/sys.h, NeolyxOS ABI 1.4).

#include "zepra/os/os.h"

#if !ZEPRA_OS_NEOLYX
#error "os_neolyx.cpp is only for NeolyxOS builds"
#endif

#include "neolyx_c_headers.h"

#include "zepra/os/dns_message.h"
#include "zepra/os/fs.h"
#include "zepra/os/log.h"
#include "zepra/os/memory.h"
#include "zepra/os/net.h"
#include "zepra/os/paths.h"
#include "zepra/os/random.h"
#include "zepra/os/time.h"

#include <cstdlib>
#include <cstring>

namespace zepra::os {

namespace {

constexpr size_t kPage = 4096;
// The kernel puts the stack at the top of the user window
// (kernel/include/mm/addrspace.h): 512 KB below 0x0FFFF000.
constexpr uintptr_t kStackTop = 0x0FFFF000u;
constexpr uintptr_t kStackSize = 512u * 1024u;

bool pathOk(std::string_view p) { return !p.empty() && p.size() < NXSYS_PATH_MAX; }

std::string str(std::string_view v) { return std::string(v); }

bool statPath(std::string_view path, nxsys_stat_t& st) {
    if (!pathOk(path)) return false;
    return nxsys_stat(str(path).c_str(), &st) >= 0;
}

} // namespace

// ---------------------------------------------------------------- files

bool exists(std::string_view path) {
    nxsys_stat_t st;
    return statPath(path, st);
}

bool isDir(std::string_view path) {
    nxsys_stat_t st;
    return statPath(path, st) && (st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFDIR;
}

bool createDirectories(std::string_view path) {
    if (!pathOk(path)) return false;
    std::string p(path);
    for (size_t i = 1; i <= p.size(); i++) {
        if (i == p.size() || p[i] == '/') {
            std::string part = p.substr(0, i);
            if (!isDir(part) && nxsys_mkdir(part.c_str(), 0700) < 0 && !isDir(part)) return false;
        }
    }
    return isDir(path);
}

bool remove(std::string_view path) {
    return pathOk(path) && nxsys_rmdir(str(path).c_str()) >= 0;  // files and empty folders
}

bool rename(std::string_view from, std::string_view to) {
    return pathOk(from) && pathOk(to) && nxsys_rename(str(from).c_str(), str(to).c_str()) >= 0;
}

int64_t fileSize(std::string_view path) {
    nxsys_stat_t st;
    if (!statPath(path, st)) return -1;
    return static_cast<int64_t>(st.st_size);
}

bool listDir(std::string_view path, const std::function<void(const DirEntry&)>& fn) {
    if (!pathOk(path)) return false;
    // The kernel copies at most `count` entries per call and has no cursor:
    // ask for a large batch (entries are 280 bytes each)
    constexpr uint32_t kMax = 256;
    nxsys_dirent_t* entries = static_cast<nxsys_dirent_t*>(std::malloc(sizeof(nxsys_dirent_t) * kMax));
    if (!entries) return false;
    uint32_t n = 0;
    long rc = nxsys_readdir(str(path).c_str(), entries, kMax, &n);
    if (rc < 0) { std::free(entries); return false; }
    for (uint32_t i = 0; i < n && i < kMax; i++) {
        entries[i].name[NXSYS_NAME_MAX] = '\0';
        if (!std::strcmp(entries[i].name, ".") || !std::strcmp(entries[i].name, "..")) continue;
        DirEntry e;
        e.name = entries[i].name;
        e.isDir = entries[i].type == NXSYS_DT_DIR;
        e.size = e.isDir ? 0 : static_cast<int64_t>(entries[i].size);
        fn(e);
    }
    std::free(entries);
    return true;
}

bool readFile(std::string_view path, std::string& out) {
    out.clear();
    if (!pathOk(path)) return false;
    long fd = nxsys_open(str(path).c_str(), NXSYS_O_RDONLY, 0);
    if (fd < 0) return false;
    char buf[8192];
    for (;;) {
        long n = nxsys_read(static_cast<int>(fd), buf, sizeof(buf));
        if (n < 0) { nxsys_close(static_cast<int>(fd)); return false; }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    nxsys_close(static_cast<int>(fd));
    return true;
}

bool writeFileAtomic(std::string_view path, std::string_view data) {
    if (!pathOk(path)) return false;
    std::string tmp = str(path) + ".tmp";
    if (!pathOk(tmp)) return false;
    long fd = nxsys_open(tmp.c_str(), NXSYS_O_WRONLY | NXSYS_O_CREATE | NXSYS_O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < data.size()) {
        long n = nxsys_write(static_cast<int>(fd), data.data() + done, data.size() - done);
        if (n <= 0) {
            nxsys_close(static_cast<int>(fd));
            nxsys_rmdir(tmp.c_str());
            return false;
        }
        done += static_cast<size_t>(n);
    }
    nxsys_close(static_cast<int>(fd));
    // rename over an existing file: remove the old one first if the VFS refuses
    if (nxsys_rename(tmp.c_str(), str(path).c_str()) < 0) {
        nxsys_rmdir(str(path).c_str());
        if (nxsys_rename(tmp.c_str(), str(path).c_str()) < 0) {
            nxsys_rmdir(tmp.c_str());
            return false;
        }
    }
    return true;
}

bool readLink(std::string_view path, std::string& target) {
    (void)path;
    target.clear();
    return false;  // the VFS has no symbolic links
}

std::string executablePath() { return std::string(); }

// ---------------------------------------------------------------- paths

namespace {
std::string appSupportBase() {
    const std::string& user = detail::userName();
    if (!user.empty()) {
        std::string home = joinPath("/Users", user);
        if (isDir(home)) return joinPath(home, "Library");
    }
    return std::string();
}
}

std::string profileDir() {
    if (auto* o = detail::overrideFor(PathKind::Profile)) return *o;
    std::string lib = appSupportBase();
    return lib.empty() ? std::string("/tmp/zepra") : joinPath(lib, "Application Support/Zepra");
}

std::string cacheDir() {
    if (auto* o = detail::overrideFor(PathKind::Cache)) return *o;
    std::string lib = appSupportBase();
    return lib.empty() ? std::string("/tmp/zepra/cache") : joinPath(lib, "Caches/Zepra");
}

std::string downloadsDir() {
    if (auto* o = detail::overrideFor(PathKind::Downloads)) return *o;
    const std::string& user = detail::userName();
    if (!user.empty() && isDir(joinPath("/Users", user))) return joinPath(joinPath("/Users", user), "Downloads");
    return "/tmp/zepra/downloads";
}

std::vector<std::string> fontDirs() {
    std::vector<std::string> dirs;
    if (auto* o = detail::overrideFor(PathKind::FontDir)) dirs.push_back(*o);
    dirs.push_back("/System/Fonts");
    dirs.push_back("/Library/Fonts");
    return dirs;
}

// ---------------------------------------------------------------- time

uint64_t monotonicMs() { return nxsys_time(); }
uint64_t monotonicNs() { return nxsys_time() * 1000000ull; }
int64_t unixSeconds() { return static_cast<int64_t>(nxsys_rtc_unix()); }
void sleepMs(uint32_t ms) { nxsys_sleep(ms); }

// ---------------------------------------------------------------- random

// No random.get syscall yet (NeolyxOS Phase 2 item N4,
// docs/kernel/proposals/random.md). Fail closed.
bool randomBytes(void* out, size_t size) {
    (void)out;
    (void)size;
    return false;
}

bool hasSecureRandom() { return false; }

// ---------------------------------------------------------------- memory

size_t pageSize() { return kPage; }

void* reservePages(size_t size) {
    if (size == 0) return nullptr;
    size_t rounded = (size + kPage - 1) / kPage * kPage;
    void* p = std::aligned_alloc(kPage, rounded);
    if (p) std::memset(p, 0, rounded);
    return p;
}

void releasePages(void* p, size_t size) {
    (void)size;
    std::free(p);
}

// No NX bit and no mprotect: pages are never made executable
bool protectExec(void* p, size_t size) {
    (void)p;
    (void)size;
    return false;
}

MemoryInfo memoryInfo() {
    MemoryInfo info;
    if (!nxsys_abi_has(NXSYS_ABI_FLAG_MEMCLASS)) return info;
    nxsys_mem_stats_t st;
    std::memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (nxsys_mem_stats(&st, sizeof(st)) < 0) return info;
    info.totalBytes = st.total_bytes;
    info.availableBytes = st.free_bytes;
    info.processBytes = st.self_bytes;
    info.pressure = st.level == NXSYS_MEM_CRITICAL ? MemoryInfo::Pressure::Critical
                  : st.level == NXSYS_MEM_WARN     ? MemoryInfo::Pressure::Warn
                                                   : MemoryInfo::Pressure::Normal;
    return info;
}

bool stackBounds(uintptr_t& low, uintptr_t& high) {
    high = kStackTop;
    low = kStackTop - kStackSize;
    return true;
}

// ---------------------------------------------------------------- log

void logLine(std::string_view line) {
    // nxsys_debug_print uses at most 255 bytes of a NUL-terminated string
    char chunk[256];
    do {
        size_t n = line.size() < 254 ? line.size() : 254;
        std::memcpy(chunk, line.data(), n);
        bool last = n == line.size();
        if (last) chunk[n++] = '\n';
        chunk[n] = '\0';
        nxsys_debug_print(chunk);
        line.remove_prefix(last ? line.size() : n);
    } while (!line.empty());
}

void printLine(std::string_view line) { logLine(line); }

void installCrashHandler(void (*onCrash)(int)) { (void)onCrash; }

// ---------------------------------------------------------------- net

namespace {
nxsys_sockaddr_in_t sockaddrFor(const Ipv4& addr, uint16_t port) {
    nxsys_sockaddr_in_t sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.family = NXSYS_AF_INET;
    sa.port = static_cast<uint16_t>((port >> 8) | (port << 8));
    std::memcpy(sa.addr, addr.b, 4);
    return sa;
}
}

// connect blocks in the kernel for up to 16 s (no timeout argument yet,
// NeolyxOS Phase 2 item N5)
Socket tcpConnect(const Ipv4& addr, uint16_t port, int timeoutMs, std::string* error) {
    (void)timeoutMs;
    long fd = nxsys_socket(NXSYS_SOCK_STREAM, 0);
    if (fd < 0) {
        if (error) *error = "socket failed";
        return kNoSocket;
    }
    nxsys_sockaddr_in_t sa = sockaddrFor(addr, port);
    if (nxsys_connect(static_cast<int>(fd), &sa) < 0) {
        if (error) *error = "connect failed";
        nxsys_closesock(static_cast<int>(fd));
        return kNoSocket;
    }
    return fd;
}

long send(Socket s, const void* data, size_t size) {
    return nxsys_send(static_cast<int>(s), data, size);
}

// recv never blocks; -EAGAIN (-11) means nothing yet
long recv(Socket s, void* data, size_t size) {
    long n = nxsys_recv(static_cast<int>(s), data, size);
    if (n >= 0) return n;
    return n == -11 ? -2 : -1;
}

void close(Socket s) {
    if (s >= 0) nxsys_closesock(static_cast<int>(s));
}

int waitReadable(Socket s, int timeoutMs) {
    (void)s;
    // No poll: yield one tick and let the caller try recv()
    if (timeoutMs > 0) nxsys_sleep(1);
    return 1;
}

// ---- Connections that live long: no poll, no pipe, no socket options ----

void netStartup() {}

bool isIpLiteral(const std::string& text) {
    Ipv4 ip;
    return parseIpv4(text, ip);
}

// The kernel's connect blocks, so nothing is ever pending
Socket tcpConnectBegin(const std::string& address, uint16_t port, bool& pending) {
    pending = false;
    Ipv4 ip;
    if (!parseIpv4(address, ip)) return kNoSocket;
    return tcpConnect(ip, port, -1, nullptr);
}

bool tcpConnectEnd(Socket s) { return s >= 0; }

void setTimeouts(Socket s, int readMs, int writeMs) {
    (void)s;
    (void)readMs;
    (void)writeMs;
}

void setBlocking(Socket s, bool on) {
    (void)s;
    (void)on;
}

// No half-close syscall: close() ends the connection
void shutdown(Socket s) { (void)s; }

// A flag in place of a pipe; waitSocket() looks at it between ticks
WakeChannel::WakeChannel() { valid_ = true; }
WakeChannel::~WakeChannel() {}
void WakeChannel::wake() { raised_.store(true); }

int waitSocket(Socket s, bool forWrite, WakeChannel* wake, int timeoutMs) {
    int result = 0;
    if (wake && wake->raised_.exchange(false)) result |= kWaitWoken;
    if (s < 0) {
        if (!result && timeoutMs != 0) nxsys_sleep(1);
        return result;
    }
    if (forWrite) return result | kWaitWritable;
    // No poll: yield one tick and let the caller try recv()
    if (!result && timeoutMs != 0) nxsys_sleep(1);
    return result | kWaitReadable;
}

std::vector<Ipv4> dnsServers() {
    std::vector<Ipv4> out;
    if (!nxsys_abi_has(NXSYS_ABI_FLAG_NET)) return out;
    nxsys_net_if_info_t ifs[NXSYS_NET_IF_MAX];
    std::memset(ifs, 0, sizeof(ifs));
    long n = nxsys_net_if_list(ifs, NXSYS_NET_IF_MAX, sizeof(nxsys_net_if_info_t));
    if (n < 0) return out;
    uint32_t count = static_cast<uint32_t>(n) < NXSYS_NET_IF_MAX ? static_cast<uint32_t>(n) : NXSYS_NET_IF_MAX;
    for (int pass = 0; pass < 2; pass++) {  // the primary interface first
        for (uint32_t i = 0; i < count; i++) {
            if ((pass == 0) != (ifs[i].primary != 0) || !ifs[i].link_up) continue;
            for (uint32_t d = 0; d < ifs[i].dns_count && d < NXSYS_NET_DNS_MAX; d++) {
                Ipv4 ip;
                std::memcpy(ip.b, ifs[i].dns[d], 4);
                if (ip.b[0] || ip.b[1] || ip.b[2] || ip.b[3]) out.push_back(ip);
            }
        }
    }
    return out;
}

bool resolve(const std::string& host, std::vector<Ipv4>& out, int timeoutMs) {
    out.clear();
    Ipv4 lit;
    if (parseIpv4(host, lit)) {
        out.push_back(lit);
        return true;
    }
    if (host == "localhost") {
        out.push_back(Ipv4{{127, 0, 0, 1}});
        return true;
    }
    // Query ids need no secrecy from a secure source to work, but a
    // predictable id makes spoofing easier: use the secure source when there
    // is one, else mix the clock (documented gap until random.get exists)
    uint16_t id = 0;
    if (!randomBytes(&id, sizeof(id))) id = static_cast<uint16_t>(nxsys_time() * 2654435761u >> 7);
    std::vector<uint8_t> query;
    if (!dns::buildQuery(host, id, query)) return false;
    uint64_t deadline = nxsys_time() + static_cast<uint64_t>(timeoutMs > 0 ? timeoutMs : 5000);
    for (const Ipv4& server : dnsServers()) {
        long fd = nxsys_socket(NXSYS_SOCK_DGRAM, 0);
        if (fd < 0) continue;
        nxsys_sockaddr_in_t sa = sockaddrFor(server, 53);
        if (nxsys_connect(static_cast<int>(fd), &sa) < 0 ||
            nxsys_send(static_cast<int>(fd), query.data(), query.size()) < 0) {
            nxsys_closesock(static_cast<int>(fd));
            continue;
        }
        uint8_t buf[dns::kMaxUdpPayload];
        while (nxsys_time() < deadline) {
            long n = nxsys_recv(static_cast<int>(fd), buf, sizeof(buf));
            if (n > 0) {
                dns::Answer answer;
                if (dns::parseResponse(buf, static_cast<size_t>(n), id, host, answer)) {
                    for (const auto& a : answer.addresses) {
                        Ipv4 ip;
                        std::memcpy(ip.b, a.data(), 4);
                        out.push_back(ip);
                    }
                    break;
                }
            } else if (n != -11) {
                break;
            }
            nxsys_sleep(5);
        }
        nxsys_closesock(static_cast<int>(fd));
        if (!out.empty()) return true;
    }
    return false;
}

} // namespace zepra::os
