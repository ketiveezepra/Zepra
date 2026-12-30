// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_process_sandbox.cpp
 * @brief The steps of the page process sandbox, in order, each one checked
 */

#include "page_process_sandbox.hpp"

#include "landlock.hpp"
#include "syscall_filter.hpp"

#if defined(__linux__) && defined(__x86_64__)

#include <dirent.h>
#include <fcntl.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <string_view>

#endif

namespace Zepra::PageSandbox {

#if defined(__linux__) && defined(__x86_64__)

namespace {

std::atomic<bool> g_entered{false};

std::string pathOf(int fd) {
    char path[512];
    const std::string link = "/proc/self/fd/" + std::to_string(fd);
    const ssize_t size = readlink(link.c_str(), path, sizeof path);
    return size > 0 ? std::string(path, static_cast<size_t>(size)) : std::string();
}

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

// The numbers in a /proc folder; empty when it cannot be read. `own` gets the
// descriptor the listing itself used.
std::vector<int> numbersIn(const char* folder, int& own) {
    std::vector<int> numbers;
    DIR* open = opendir(folder);
    if (!open) return numbers;
    own = dirfd(open);
    while (const dirent* entry = readdir(open)) {
        const std::string_view name(entry->d_name);
        int number = -1;
        const auto parsed = std::from_chars(name.data(), name.data() + name.size(), number);
        if (parsed.ec == std::errc() && parsed.ptr == name.data() + name.size())
            numbers.push_back(number);
    }
    closedir(open);
    return numbers;
}

struct OpenFile {
    int fd;
    dev_t device;
    ino_t inode;
};

// Could this process change what the browser or another process reads? Sockets
// and pipes are for that; a file or shared memory is not.
bool isWritableFile(int fd, const struct stat& facts) {
    if (!S_ISREG(facts.st_mode)) return false;
    const int flags = fcntl(fd, F_GETFL);
    if (flags >= 0 && (flags & O_ACCMODE) == O_RDONLY) return false;
    const int seals = fcntl(fd, F_GET_SEALS);   // fails for a file on a disk
    return seals < 0 || !(seals & F_SEAL_WRITE);
}

// Whatever is open now stays usable afterwards, so it must be exactly what
// the caller knows about. `own` is a descriptor of this file, `found` gets
// the others.
Failure checkDescriptors(const std::vector<int>& listed, int own, std::vector<OpenFile>& found, std::string& detail) {
    int listing = -1;
    const std::vector<int> open = numbersIn("/proc/self/fd", listing);
    detail = "/proc/self/fd";
    if (open.empty()) return Failure::DescriptorCheck;
    for (int fd : open) {
        if (fd == listing || fd == own) continue;
        const std::string path = pathOf(fd);
        struct stat facts {};
        detail = std::to_string(fd) + " is " + path;
        if (path.empty() || fstat(fd, &facts) != 0) return Failure::DescriptorCheck;
        const bool isNull = path == "/dev/null";
        if (std::find(listed.begin(), listed.end(), fd) == listed.end() && !(fd <= 2 && isNull))
            return Failure::UnexpectedDescriptor;
        if (path.starts_with("/dev/") && !isNull) return Failure::DeviceDescriptor;
        if (S_ISSOCK(facts.st_mode) && !isConnectedSeqpacket(fd)) return Failure::SocketDescriptor;
        if (isWritableFile(fd, facts)) return Failure::WritableFile;
        found.push_back({fd, facts.st_dev, facts.st_ino});
    }
    detail.clear();
    return Failure::None;
}

// Runs with the filter on, when nothing can be opened any more: `known` is
// what checkDescriptors() saw. A new descriptor is always below `limit`.
Failure checkNothingWasOpened(const std::vector<OpenFile>& known, int limit, std::string& detail) {
    for (int fd = 0; fd < limit; ++fd) {
        struct stat facts {};
        // Not fstat(): the C library may use newfstatat(), which is refused
        if (syscall(SYS_fstat, fd, &facts) != 0) {
            if (errno == EBADF) continue;
            detail = std::to_string(fd);
            return Failure::DescriptorCheck;
        }
        const bool same = std::any_of(known.begin(), known.end(), [&](const OpenFile& one) {
            return one.fd == fd && one.device == facts.st_dev && one.inode == facts.st_ino;
        });
        if (same) continue;
        detail = std::to_string(fd) + " was opened while the sandbox started";
        return Failure::UnexpectedDescriptor;
    }
    return Failure::None;
}

// `maps` is /proc/self/maps, opened before. Plain read(), because it runs with
// the filter on as well.
Failure checkMappings(int maps, std::string& detail) {
    std::string text;
    char part[4096];
    for (;;) {
        const ssize_t size = read(maps, part, sizeof part);
        if (size < 0 && errno == EINTR) continue;
        if (size < 0 || (size == 0 && text.empty())) {
            detail = "/proc/self/maps";
            return Failure::DescriptorCheck;
        }
        if (size == 0) break;
        text.append(part, static_cast<size_t>(size));
    }
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        const size_t path = line.find('/');
        if (path == std::string_view::npos) continue;
        const std::string_view name = line.substr(path);
        if (name.starts_with("/dev/") && !name.starts_with("/dev/zero")) {
            detail = name;
            return Failure::DeviceMapping;
        }
    }
    return Failure::None;
}

bool limit(__rlimit_resource resource, rlim_t most) {
    rlimit now{};
    if (getrlimit(resource, &now) != 0) return false;
    const rlim_t value = std::min(most, now.rlim_max);
    const rlimit lowered{value, value};
    return setrlimit(resource, &lowered) == 0 && getrlimit(resource, &now) == 0 && now.rlim_cur == value &&
           now.rlim_max == value;
}

// The filter must answer these itself. Landlock would let an O_PATH open
// through, so a success or another error means that the filter is not there.
bool filterAnswers() {
    const long opened = syscall(SYS_openat, AT_FDCWD, "/", O_PATH | O_CLOEXEC);
    if (opened >= 0 || errno != EPERM) return false;
    const long connected = syscall(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    return connected < 0 && errno == EPERM;
}

} // namespace

State enterPageProcessSandbox(const Options& options) {
    State state;
    const auto failed = [&](Failure failure, int number) {
        state.failure = failure;
        state.errorNumber = number;
        return state;
    };
    if (g_entered.exchange(true)) return failed(Failure::AlreadyEntered, 0);

    // The limit comes first: no thread can get a number above it from here on,
    // so the second check of the descriptors has an end
    rlimit files{};
    if (!limit(RLIMIT_CORE, 0) || !limit(RLIMIT_NOFILE, options.mostDescriptors) ||
        getrlimit(RLIMIT_NOFILE, &files) != 0)
        return failed(Failure::ResourceLimits, errno);

    // Then what needs /proc, which cannot be opened later
    errno = 0;
    const int maps = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps < 0) {
        state.detail = "/proc/self/maps";
        return failed(Failure::DescriptorCheck, errno);
    }
    std::vector<OpenFile> known;
    if (const Failure found = checkDescriptors(options.descriptors, maps, known, state.detail); found != Failure::None)
        return failed(found, found == Failure::DescriptorCheck ? errno : 0);
    int listing = -1;   // not a thread, even when a thread has the same number
    const size_t threads = numbersIn("/proc/self/task", listing).size();
    if (threads == 0) {
        state.detail = "/proc/self/task";
        return failed(Failure::DescriptorCheck, errno);
    }

    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1)
        return failed(Failure::NoNewPrivileges, errno);
    // Other processes of the user cannot attach or read the memory. It also
    // stops core dumps that go to a crash program, which the limit does not.
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0 || prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 0)
        return failed(Failure::Dumpable, errno);

    const LandlockResult landlock = refuseAllWithLandlock(threads == 1);
    state.landlock = landlock.state;
    state.landlockVersion = landlock.version;
    if (landlock.state == LandlockState::NotApplied) return failed(Failure::Landlock, landlock.errorNumber);

    std::vector<sock_filter> filter = pageProcessFilter(getpid());
    const sock_fprog program{static_cast<unsigned short>(filter.size()), filter.data()};
    const long installed = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
    if (installed > 0) {   // the number of the thread that could not follow
        state.detail = "thread " + std::to_string(installed);
        return failed(Failure::ThreadNotCovered, 0);
    }
    if (installed != 0) return failed(Failure::SeccompInstall, errno);
    if (!filterAnswers()) return failed(Failure::Verification, errno);

    // From here on no thread can start to open or map anything, so these also
    // find what one did during the steps above. Only a call that was already
    // running when the filter came can still end later.
    if (const Failure found = checkMappings(maps, state.detail); found != Failure::None)
        return failed(found, found == Failure::DescriptorCheck ? errno : 0);
    close(maps);
    if (const Failure found = checkNothingWasOpened(known, static_cast<int>(files.rlim_cur), state.detail);
        found != Failure::None)
        return failed(found, found == Failure::DescriptorCheck ? errno : 0);

    state.failure = Failure::None;
    return state;
}

#else

State enterPageProcessSandbox(const Options&) {
    State state;
    state.failure = Failure::UnsupportedPlatform;
    return state;
}

#endif

const char* describe(Failure failure) {
    switch (failure) {
        case Failure::None: return "the sandbox is on";
        case Failure::NotEntered: return "the sandbox was not started";
        case Failure::UnsupportedPlatform: return "no sandbox for this system or processor";
        case Failure::AlreadyEntered: return "the sandbox was started twice";
        case Failure::DescriptorCheck: return "could not check the open files";
        case Failure::UnexpectedDescriptor: return "a file is open that should not be";
        case Failure::DeviceDescriptor: return "a device is open";
        case Failure::SocketDescriptor: return "a socket of the wrong kind is open";
        case Failure::DeviceMapping: return "memory of a device is mapped";
        case Failure::NoNewPrivileges: return "could not set no_new_privs";
        case Failure::Dumpable: return "could not protect the process memory";
        case Failure::ResourceLimits: return "could not set the resource limits";
        case Failure::Landlock: return "could not apply Landlock";
        case Failure::SeccompInstall: return "could not install the system call filter";
        case Failure::ThreadNotCovered: return "a thread did not take the system call filter";
        case Failure::Verification: return "the system call filter did not refuse a test call";
        case Failure::WritableFile: return "a file or shared memory is open for writing";
    }
    return "unknown failure";
}

const char* describe(LandlockState state) {
    switch (state) {
        case LandlockState::NotApplied: return "not applied";
        case LandlockState::Unsupported: return "not supported by the kernel";
        case LandlockState::NewThreadsOnly: return "this thread and new threads";
        case LandlockState::AllThreads: return "all threads";
    }
    return "unknown";
}

} // namespace Zepra::PageSandbox
