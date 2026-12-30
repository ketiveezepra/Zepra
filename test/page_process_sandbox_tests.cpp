// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_process_sandbox_tests.cpp
 * @brief The page process sandbox, tried from inside real child processes
 *
 * Each test starts this program again (see runChild()). The child enters the
 * sandbox, tries things and sends what happened over its channel. Every
 * refused operation also runs in a child without the sandbox: a refusal
 * counts only when that child gets a different answer.
 */

#include "channel.hpp"
#include "landlock.hpp"
#include "page_process_sandbox.hpp"
#include "process_launcher.hpp"
#include "rpc.hpp"
#include "shared_memory.hpp"
#include "syscall_filter.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/io_uring.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/ucontext.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

using namespace Zepra;
using namespace std::chrono_literals;
using Ipc::Channel;
using Ipc::MessageType;
using Ipc::UniqueFd;
using PageSandbox::Failure;
using PageSandbox::LandlockState;

namespace {

constexpr Ipc::ChannelOptions kBrowserEvents{Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kPageEvents{Ipc::Side::Page, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kBrowserRpc{Ipc::Side::Browser, Ipc::Pipe::Rpc, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kPageRpc{Ipc::Side::Page, Ipc::Pipe::Rpc, Ipc::LockKind::Web};

// The child's descriptors: the two channels, and its error output
constexpr int kEvents = 3, kRpc = 4;
const std::vector<int> kChildDescriptors = {2, kEvents, kRpc};

char g_secret[] = "only the browser knows this";   // what the children try to read in this process

// ---------------------------------------------------------------------------
// Child: what must be refused
// ---------------------------------------------------------------------------

struct Probe {
    const char* name;
    int refusal;   // the errno the sandbox gives
    std::function<long()> run;
    /// Some systems refuse this to every program (Yama, sysctls), and then
    /// nothing shows that the sandbox did it
    bool mayBeRefusedAnyway = false;
};

std::vector<Probe> refusedOperations(pid_t parent, void* secret, int spare) {
    static char buffer[4096];
    static struct stat facts;
    static const char* const noArguments[] = {"x", nullptr};
    const auto call = [](auto... arguments) { return [=] { return syscall(arguments...); }; };
    const std::string memory = "/proc/" + std::to_string(parent) + "/mem";
    const std::string status = "/proc/" + std::to_string(parent) + "/environ";
    const long parentClock = (~static_cast<long>(parent) << 3) | 2;

    std::vector<Probe> probes = {
        // Files
        {"open()", EPERM, [] { return ::open("/etc/passwd", O_RDONLY); }},
        {"open", EPERM, call(SYS_open, "/etc/passwd", O_RDONLY)},
        {"open O_PATH", EPERM, call(SYS_openat, AT_FDCWD, "/", O_PATH)},
        {"creat", EPERM, call(SYS_creat, "/proc/version", 0600)},
        {"openat2", EPERM, call(SYS_openat2, AT_FDCWD, "/", nullptr, 24)},
        {"fopen", EPERM, [] { return fopen("/etc/hostname", "r") ? 0L : -1L; }},
        {"stat()", EPERM, [] { return ::stat("/etc/passwd", &facts); }},
        {"stat", EPERM, call(SYS_stat, "/etc/passwd", &facts)},
        {"lstat", EPERM, call(SYS_lstat, "/etc/passwd", &facts)},
        {"newfstatat", EPERM, call(SYS_newfstatat, AT_FDCWD, "/etc/passwd", &facts, 0)},
        {"statx", EPERM, call(SYS_statx, AT_FDCWD, "/etc/passwd", 0, 0, buffer)},
        {"access", EPERM, call(SYS_access, "/etc/passwd", F_OK)},
        {"readlink", EPERM, call(SYS_readlink, "/proc/self/exe", buffer, sizeof buffer)},
        {"getcwd", EPERM, call(SYS_getcwd, buffer, sizeof buffer)},
        {"chdir", EPERM, call(SYS_chdir, "/")},
        {"mkdir", EPERM, call(SYS_mkdir, "/", 0700)},
        {"unlink", EPERM, call(SYS_unlink, "/nonexistent")},
        {"rename", EPERM, call(SYS_rename, "/nonexistent", "/nonexistent2")},
        {"symlink", EPERM, call(SYS_symlink, "x", "/")},
        {"getdents64", EPERM, call(SYS_getdents64, -1, buffer, sizeof buffer)},
        {"inotify_init1", EPERM, call(SYS_inotify_init1, 0)},
        {"name_to_handle_at", EPERM, call(SYS_name_to_handle_at, -1, "", buffer, buffer, 0)},
        {"fchmod", EPERM, call(SYS_fchmod, -1, 0600)},
        {"fchown", EPERM, call(SYS_fchown, -1, 0, 0)},
        {"futimens", EPERM, call(SYS_utimensat, -1, nullptr, nullptr, 0)},
        {"fsetxattr", EPERM, call(SYS_fsetxattr, -1, "user.x", "", 0, 0)},
        {"flock", EPERM, call(SYS_flock, -1, 0)},
        {"ftruncate", EPERM, call(SYS_ftruncate, -1, 0)},
        {"fallocate", EPERM, call(SYS_fallocate, -1, 0, 0, 1)},
        {"memfd_create", EPERM, call(SYS_memfd_create, "x", 0)},
        {"splice", EPERM, call(SYS_splice, -1, nullptr, -1, nullptr, 1, 0)},
        {"copy_file_range", EPERM, call(SYS_copy_file_range, -1, nullptr, -1, nullptr, 1, 0)},
        {"sendfile", EPERM, call(SYS_sendfile, -1, -1, nullptr, 1)},

        // Programs and processes
        {"execve", EPERM, call(SYS_execve, "/nonexistent", noArguments, noArguments + 1)},
        {"execveat", EPERM, call(SYS_execveat, -1, "", noArguments, noArguments + 1, AT_EMPTY_PATH)},
        {"fork()", EPERM,
         [] {
             const pid_t pid = ::fork();
             if (pid == 0) _exit(0);
             if (pid > 0) waitpid(pid, nullptr, 0);
             return static_cast<long>(pid);
         }},
        {"fork", EPERM,
         [] {
             const long pid = syscall(SYS_fork);
             if (pid == 0) _exit(0);
             if (pid > 0) waitpid(static_cast<pid_t>(pid), nullptr, 0);
             return pid;
         }},
        {"clone as a process", EPERM,
         [] {
             const long pid = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
             if (pid == 0) _exit(0);
             if (pid > 0) waitpid(static_cast<pid_t>(pid), nullptr, 0);
             return pid;
         }},
        {"clone3", ENOSYS, call(SYS_clone3, nullptr, 0)},
        {"posix_spawn", EPERM,
         [] {
             pid_t pid = -1;
             const int error = posix_spawn(&pid, "/bin/true", nullptr, nullptr, const_cast<char**>(noArguments), environ);
             if (error == 0) waitpid(pid, nullptr, 0);
             errno = error;
             return error == 0 ? 0L : -1L;
         }},
        {"unshare", EPERM, call(SYS_unshare, 0)},
        {"setns", EPERM, call(SYS_setns, -1, 0)},
        {"wait4", EPERM, call(SYS_wait4, -1, nullptr, WNOHANG, nullptr)},
        {"personality", EPERM, call(SYS_personality, 0xffffffffUL)},
        {"setuid", EPERM, call(SYS_setuid, getuid())},

        // Sockets
        {"socket()", EPERM, [] { return ::socket(AF_INET, SOCK_STREAM, 0); }},
        {"socket unix", EPERM, call(SYS_socket, AF_UNIX, SOCK_STREAM, 0)},
        {"socket netlink", EPERM, call(SYS_socket, AF_NETLINK, SOCK_RAW, 0)},
        {"socketpair", EPERM, call(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, buffer)},
        {"connect", EPERM,
         [=] {
             sockaddr_in address{};
             address.sin_family = AF_INET;
             address.sin_port = htons(80);
             address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
             return static_cast<long>(::connect(spare, reinterpret_cast<sockaddr*>(&address), sizeof address));
         }},
        {"bind", EPERM, call(SYS_bind, -1, nullptr, 0)},
        {"listen", EPERM, call(SYS_listen, -1, 1)},
        {"accept4", EPERM, call(SYS_accept4, -1, nullptr, nullptr, 0)},
        {"getsockopt", EPERM, call(SYS_getsockopt, -1, 0, 0, nullptr, nullptr)},
        {"setsockopt", EPERM, call(SYS_setsockopt, -1, 0, 0, nullptr, 0)},
        {"sendto with an address", EPERM, call(SYS_sendto, -1, buffer, 1, 0, buffer, 16)},
        {"send out of band", EPERM, call(SYS_sendto, spare, buffer, 1, MSG_OOB, nullptr, 0)},
        {"receive out of band", EPERM, call(SYS_recvfrom, spare, buffer, 1, MSG_OOB, nullptr, nullptr)},
        {"send a descriptor", EPERM,
         [=] {
             alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
             iovec part{buffer, 1};
             msghdr message{};
             message.msg_iov = &part;
             message.msg_iovlen = 1;
             message.msg_control = control;
             message.msg_controllen = sizeof control;
             cmsghdr* header = CMSG_FIRSTHDR(&message);
             header->cmsg_level = SOL_SOCKET;
             header->cmsg_type = SCM_RIGHTS;
             header->cmsg_len = CMSG_LEN(sizeof(int));
             std::memcpy(CMSG_DATA(header), &spare, sizeof(int));
             return static_cast<long>(::sendmsg(spare, &message, MSG_DONTWAIT));
         }},
        {"sendmmsg", EPERM, call(SYS_sendmmsg, -1, nullptr, 0, 0)},

        // The browser process
        {"ptrace the parent", EPERM, call(SYS_ptrace, PTRACE_SEIZE, parent, 0, 0), true},
        {"process_vm_readv of the parent", EPERM,
         [=] {
             iovec local{buffer, sizeof g_secret}, remote{secret, sizeof g_secret};
             const ssize_t size = process_vm_readv(parent, &local, 1, &remote, 1, 0);
             return static_cast<long>(size);
         },
         true},
        {"process_vm_writev of the parent", EPERM,
         [=] {
             char same = g_secret[0];
             iovec local{&same, 1}, remote{secret, 1};
             return static_cast<long>(process_vm_writev(parent, &local, 1, &remote, 1, 0));
         },
         true},
        {"open /proc/<parent>/mem", EPERM, [=] { return static_cast<long>(::open(memory.c_str(), O_RDONLY)); }, true},
        {"open /proc/<parent>/environ", EPERM, [=] { return static_cast<long>(::open(status.c_str(), O_RDONLY)); }, true},
        {"kill the parent", EPERM, [=] { return static_cast<long>(::kill(parent, 0)); }},
        {"kill the process group", EPERM, call(SYS_kill, 0, 0)},
        {"kill everything", EPERM, call(SYS_kill, -1, 0)},
        {"tkill the parent", EPERM, call(SYS_tkill, parent, 0)},
        {"tgkill the parent", EPERM, call(SYS_tgkill, parent, parent, 0)},
        {"sigqueue to the parent", EPERM, [=] { return static_cast<long>(sigqueue(parent, 0, sigval{})); }},
        {"pidfd_open the parent", EPERM, call(SYS_pidfd_open, parent, 0)},
        {"pidfd_send_signal", EPERM, call(SYS_pidfd_send_signal, -1, 0, nullptr, 0)},
        {"pidfd_getfd", EPERM, call(SYS_pidfd_getfd, -1, 0, 0)},
        {"kcmp", EPERM, call(SYS_kcmp, parent, parent, 1 /* KCMP_VM */, 0, 0), true},
        {"process_madvise", EPERM, call(SYS_process_madvise, -1, nullptr, 0, 0, 0)},
        {"limits of the parent", EPERM, call(SYS_prlimit64, parent, RLIMIT_NOFILE, nullptr, buffer)},
        {"affinity of the parent", ENOSYS, call(SYS_sched_getaffinity, parent, 128, buffer)},
        {"CPU clock of the parent", EINVAL, call(SYS_clock_gettime, parentClock, buffer)},
        {"O_ASYNC", EPERM,   // before F_SETOWN: together they send the parent a deadly SIGIO
         [=] {
             const long result = ::fcntl(spare, F_SETFL, O_ASYNC);
             if (result == 0) ::fcntl(spare, F_SETFL, 0);
             return result;
         }},
        {"F_SETOWN", EPERM, call(SYS_fcntl, spare, F_SETOWN, parent)},
        {"F_SETSIG", EPERM, call(SYS_fcntl, spare, F_SETSIG, 0)},
        {"shmget", EPERM, call(SYS_shmget, 0x7a657072, 0, 0)},
        {"semget", EPERM, call(SYS_semget, 0x7a657072, 0, 0)},
        {"msgget", EPERM, call(SYS_msgget, 0x7a657072, 0)},
        {"mq_open", EPERM, call(SYS_mq_open, nullptr, 0, 0, nullptr)},
        {"keyctl", EPERM, call(SYS_keyctl, 0 /* KEYCTL_GET_KEYRING_ID */, -2 /* the process's */, 1)},
        {"add_key", EPERM, call(SYS_add_key, nullptr, nullptr, nullptr, 0, 0)},
        {"request_key", EPERM, call(SYS_request_key, nullptr, nullptr, nullptr, 0)},

        // Parts of the kernel with many bugs
        {"io_uring_setup", EPERM,
         [] {
             io_uring_params parameters{};
             return syscall(SYS_io_uring_setup, 4, &parameters);
         },
         true},
        {"io_uring_enter", EPERM, call(SYS_io_uring_enter, -1, 0, 0, 0, nullptr, 0), true},
        {"io_uring_register", EPERM, call(SYS_io_uring_register, -1, 0, nullptr, 0), true},
        {"bpf", EPERM, call(SYS_bpf, 0, 1, 64), true},
        {"userfaultfd", EPERM, call(SYS_userfaultfd, O_CLOEXEC | 1 /* UFFD_USER_MODE_ONLY */), true},
        {"perf_event_open", EPERM, call(SYS_perf_event_open, nullptr, 0, -1, -1, 0), true},
        {"ioctl", EPERM, call(SYS_ioctl, spare, FIONREAD, buffer)},
        {"timer_create", EPERM, call(SYS_timer_create, CLOCK_MONOTONIC, nullptr, buffer)},
        {"timerfd_create", EPERM, call(SYS_timerfd_create, CLOCK_MONOTONIC, 0)},
        {"signalfd4", EPERM, call(SYS_signalfd4, -1, buffer, 8, 0)},
        {"epoll_create1", EPERM, call(SYS_epoll_create1, 0)},
        {"futex PI lock", ENOSYS, call(SYS_futex, nullptr, FUTEX_UNLOCK_PI, 0, nullptr, nullptr, 0)},
        {"madvise mergeable", EINVAL,
         [] {
             void* page = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
             return static_cast<long>(madvise(page, 4096, MADV_MERGEABLE));
         },
         true},

        // Undoing the sandbox
        {"set the dumpable flag", EPERM, call(SYS_prctl, PR_SET_DUMPABLE, 1, 0, 0, 0)},
        {"clear the death signal", EPERM, call(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0)},
        {"allow a tracer", EPERM, call(SYS_prctl, PR_SET_PTRACER, 0, 0, 0, 0), true},
        {"setrlimit", EPERM,
         [] {
             rlimit now{};
             getrlimit(RLIMIT_CORE, &now);
             return static_cast<long>(setrlimit(RLIMIT_CORE, &now));
         }},
        {"another filter", EPERM,
         [] {
             uint32_t action = SECCOMP_RET_ALLOW;
             return syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action);
         }},
        {"sched_setaffinity", EPERM,
         [] {
             cpu_set_t all;
             std::memset(&all, 0xFF, sizeof all);
             return static_cast<long>(sched_setaffinity(0, sizeof all, &all));
         }},
    };
    return probes;
}

// ---------------------------------------------------------------------------
// Child: what must still work
// ---------------------------------------------------------------------------

void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(std::string(what) + " (" + strerror(errno) + ")");
}

uint64_t runMachineCode(bool writableWhileExecutable) {
    const unsigned char code[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};   // mov eax, 42; ret
    const int first = PROT_READ | PROT_WRITE | (writableWhileExecutable ? PROT_EXEC : 0);
    void* page = mmap(nullptr, 4096, first, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(page != MAP_FAILED, "mmap");
    std::memcpy(page, code, sizeof code);
    if (!writableWhileExecutable) check(mprotect(page, 4096, PROT_READ | PROT_EXEC) == 0, "mprotect");
    int (*function)();
    std::memcpy(&function, &page, sizeof function);
    const int result = function();
    check(munmap(page, 4096) == 0, "munmap");
    return static_cast<uint64_t>(result);
}

struct Task {
    const char* name;
    std::function<void()> run;   // throws when it does not work
};

// The browser's side passes no channels: it only needs the names
std::vector<Task> workingOperations(Channel* events, Channel* rpc) {
    return {
        {"threads, mutexes and condition variables",
         [] {
             std::mutex mutex;
             std::condition_variable changed;
             int turn = 0;
             std::vector<std::thread> threads;
             for (int i = 0; i < 16; ++i)
                 threads.emplace_back([&, i] {
                     std::unique_lock lock(mutex);
                     changed.wait(lock, [&] { return turn == i; });
                     ++turn;
                     changed.notify_all();
                 });
             for (std::thread& one : threads) one.join();
             check(turn == 16, "turns");
         }},
        {"threads that allocate",
         [] {
             std::atomic<size_t> total{0};
             std::vector<std::thread> threads;
             for (int i = 0; i < 8; ++i)
                 threads.emplace_back([&] {
                     std::vector<std::string> kept;
                     for (size_t n = 0; n < 2000; ++n) kept.emplace_back(n * 7 % 5000, 'x');
                     for (const std::string& one : kept) total += one.size();
                 });
             for (std::thread& one : threads) one.join();
             check(total > 0, "allocations");
         }},
        {"a futex wait with a timeout",
         [] {
             std::mutex mutex;
             std::condition_variable never;
             std::unique_lock lock(mutex);
             const auto start = std::chrono::steady_clock::now();
             check(never.wait_for(lock, 30ms) == std::cv_status::timeout, "timeout");
             check(std::chrono::steady_clock::now() - start >= 30ms, "duration");
             int word = 0;
             errno = 0;
             check(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, nullptr, nullptr, 0) == -1 && errno == EAGAIN, "futex");
         }},
        {"stack bounds of a worker thread",
         [] {
             int result = -1;
             size_t size = 0;
             std::thread([&] {
                 pthread_attr_t attributes;
                 result = pthread_getattr_np(pthread_self(), &attributes);
                 void* address = nullptr;
                 if (result == 0) pthread_attr_getstack(&attributes, &address, &size);
                 if (result == 0) pthread_attr_destroy(&attributes);
             }).join();
             errno = result;
             check(result == 0 && size > 0, "pthread_getattr_np");
             check(std::thread::hardware_concurrency() > 0, "hardware_concurrency");
         }},
        {"large and growing allocations",
         [] {
             for (size_t megabytes : {1, 16, 64}) {
                 char* memory = static_cast<char*>(malloc(megabytes << 20));
                 check(memory != nullptr, "malloc");
                 memory[(megabytes << 20) - 1] = 1;
                 memory = static_cast<char*>(realloc(memory, megabytes << 21));
                 check(memory != nullptr && memory[(megabytes << 20) - 1] == 1, "realloc");
                 free(memory);
             }
         }},
        {"mapping executable memory", [] { check(runMachineCode(true) == 42, "result"); }},
        {"making memory executable", [] { check(runMachineCode(false) == 42, "result"); }},
        {"clocks",
         [] {
             timespec time{};
             for (clockid_t clock : {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
                                     CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW}) {
                 check(clock_gettime(clock, &time) == 0, "clock_gettime");
                 check(syscall(SYS_clock_gettime, clock, &time) == 0, "the system call");
             }
             const auto start = std::chrono::steady_clock::now();
             std::this_thread::sleep_for(20ms);
             check(std::chrono::steady_clock::now() - start >= 20ms, "sleep");
             check(::time(nullptr) > 1'700'000'000, "time");
         }},
        {"the time zone loaded before",
         [] {
             const time_t january = 1'768'478'400;   // 2026-01-15 12:00 UTC
             tm local{};
             localtime_r(&january, &local);
             check(local.tm_hour == 9 && local.tm_gmtoff == -3 * 3600, "UTC-3");
         }},
        {"exceptions, random numbers and names",
         [] {
             bool caught = false;
             try {
                 throw std::out_of_range("x");
             } catch (const std::exception&) {
                 caught = true;
             }
             check(caught, "exception");
             char bytes[16];
             check(getrandom(bytes, sizeof bytes, 0) == sizeof bytes, "getrandom");
             check(pthread_setname_np(pthread_self(), "page") == 0, "name");
             rusage usage{};
             rlimit files{};
             check(getrusage(RUSAGE_SELF, &usage) == 0 && getrlimit(RLIMIT_NOFILE, &files) == 0, "usage");
             check(files.rlim_cur == 64 && files.rlim_max == 64, "descriptor limit");
         }},
        {"waking a poll",
         [] {
             const UniqueFd wake(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
             check(static_cast<bool>(wake), "eventfd");
             std::thread other([&] {
                 std::this_thread::sleep_for(10ms);
                 const uint64_t one = 1;
                 check(write(wake.get(), &one, sizeof one) == sizeof one, "write");
             });
             pollfd wait{wake.get(), POLLIN, 0};
             const int ready = ::poll(&wait, 1, 10'000);
             other.join();
             check(ready == 1, "poll");
         }},
        {"signals to itself",
         [] {
             static std::atomic<int> seen{0};
             struct sigaction action {};
             action.sa_handler = [](int) { ++seen; };
             check(sigaction(SIGUSR1, &action, nullptr) == 0, "sigaction");
             check(raise(SIGUSR1) == 0 && seen == 1, "raise");
             std::thread worker([] { std::this_thread::sleep_for(50ms); });
             check(pthread_kill(worker.native_handle(), 0) == 0, "pthread_kill");
             worker.join();
         }},
        {"memory from the browser",
         [events] {
             for (MessageType expected : {MessageType::SurfaceBuffer, MessageType::FontData}) {
                 pollfd wait{events->fd(), POLLIN, 0};
                 check(::poll(&wait, 1, 20'000) == 1, "poll");
                 Ipc::Message message;
                 check(events->receive(message) == Ipc::ReceiveResult::Message && message.type == expected, "message");
                 const bool surface = expected == MessageType::SurfaceBuffer;
                 const auto memory = Ipc::SharedMemory::map(
                     std::move(message.descriptor), Ipc::Reader(message.payload).u32(),
                     surface ? Ipc::SharedMemory::Access::ReadWrite : Ipc::SharedMemory::Access::ReadOnly);
                 check(memory.has_value(), "map");
                 if (surface) std::memset(memory->data(), 0x5A, memory->size());
                 else check(std::memcmp(memory->data(), "font", 4) == 0, "contents");
             }
         }},
        {"requests from many threads",
         [rpc] {
             Ipc::RpcClient client(*rpc);
             std::atomic<int> right{0};
             std::vector<std::thread> callers;
             for (uint32_t i = 0; i < 16; ++i)
                 callers.emplace_back([&, i] {
                     const std::vector<uint8_t> body(i * 3000 + 1, static_cast<uint8_t>(i));
                     const auto answer = client.call(MessageType::Fetch, body, 20s);
                     if (answer && answer->body == body) ++right;
                 });
             for (std::thread& one : callers) one.join();
             check(right == 16, "answers");
         }},
    };
}

// ---------------------------------------------------------------------------
// Child: a stand-in for a kernel that refuses one step
// ---------------------------------------------------------------------------

struct Obstacle {
    const char* name;
    long call;
    long argument;   // the first argument it applies to, -1 for any
    int answer;      // the errno; 0 makes the call seem to work
    Failure expected;
};
const Obstacle kObstacles[] = {
    {"no no_new_privs", SYS_prctl, PR_GET_NO_NEW_PRIVS, EINVAL, Failure::NoNewPrivileges},
    {"no dumpable flag", SYS_prctl, PR_SET_DUMPABLE, EINVAL, Failure::Dumpable},
    {"dumpable flag not kept", SYS_prctl, PR_SET_DUMPABLE, 0, Failure::Dumpable},
    {"no limits", SYS_prlimit64, -1, EPERM, Failure::ResourceLimits},
    {"broken Landlock", 444, -1, EPERM, Failure::Landlock},
    {"Landlock not applied", 446, -1, EPERM, Failure::Landlock},
    {"no Landlock", 444, -1, ENOSYS, Failure::None},
    {"Landlock switched off", 444, -1, EOPNOTSUPP, Failure::None},
    {"no seccomp", SYS_seccomp, -1, ENOSYS, Failure::SeccompInstall},
    {"seccomp refused", SYS_seccomp, -1, EACCES, Failure::SeccompInstall},
    {"seccomp only seems to work", SYS_seccomp, -1, 0, Failure::Verification},
};

bool putInTheWay(const Obstacle& obstacle) {
    const auto number = static_cast<uint32_t>(obstacle.call);
    const bool any = obstacle.argument < 0;
    sock_filter code[] = {
        {BPF_LD | BPF_W | BPF_ABS, 0, 0, offsetof(seccomp_data, nr)},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 3, number},
        {BPF_LD | BPF_W | BPF_ABS, 0, 0,
         static_cast<uint32_t>(any ? offsetof(seccomp_data, nr) : offsetof(seccomp_data, args))},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 1, any ? number : static_cast<uint32_t>(obstacle.argument)},
        {BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | static_cast<uint32_t>(obstacle.answer)},
        {BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW},
    };
    const sock_fprog program{std::size(code), code};
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0) == 0;
}

// Stands for a library thread that is busy while the sandbox starts: opens
// something between the checks of open files and the system call filter. A trap
// on the first Landlock call makes that the same moment in every run.
void (*g_meanwhile)() = nullptr;

bool runMeanwhile(void (*action)()) {
    g_meanwhile = action;
    struct sigaction trap {};
    trap.sa_flags = SA_SIGINFO;
    trap.sa_sigaction = [](int, siginfo_t*, void* context) {
        g_meanwhile();
        static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RAX] = -ENOSYS;   // as if there were no Landlock
    };
    sock_filter code[] = {
        {BPF_LD | BPF_W | BPF_ABS, 0, 0, offsetof(seccomp_data, nr)},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 444 /* landlock_create_ruleset */},
        {BPF_RET | BPF_K, 0, 0, SECCOMP_RET_TRAP},
        {BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW},
    };
    const sock_fprog program{std::size(code), code};
    return sigaction(SIGSYS, &trap, nullptr) == 0 && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0) == 0;
}

// Memory of a device: a file in /dev stands in for the GPU
bool mapDevice() {
    const std::string path = "/dev/shm/zepra-sandbox-test-" + std::to_string(getpid());
    const UniqueFd file(::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    unlink(path.c_str());
    return ftruncate(file.get(), 4096) == 0 && mmap(nullptr, 4096, PROT_READ, MAP_SHARED, file.get(), 0) != MAP_FAILED;
}

// ---------------------------------------------------------------------------
// Child: main
// ---------------------------------------------------------------------------

class Reporter {
public:
    explicit Reporter(Channel& channel) : channel_(channel) {}
    void line(const std::string& name, const std::string& value) {
        Ipc::Writer writer;
        writer.string(name).string(value);
        if (channel_.sendWaiting(MessageType::Console, writer.payload(), 20s) != Ipc::SendResult::Sent) _exit(90);
    }
    // Must be called before trying anything else; false when the sandbox is not on
    bool enter(const PageSandbox::Options& options) {
        const PageSandbox::State state = PageSandbox::enterPageProcessSandbox(options);
        line("failure", std::to_string(static_cast<int>(state.failure)));
        line("errno", std::to_string(state.errorNumber));
        line("detail", state.detail);
        line("landlock", std::to_string(static_cast<int>(state.landlock)));
        line("landlock version", std::to_string(state.landlockVersion));
        return state.active();
    }

private:
    Channel& channel_;
};

std::string outcome(long result, int error) { return result >= 0 ? "allowed" : "errno " + std::to_string(error); }

int runChild(int count, char** arguments) {
    const std::string mode = count > 2 ? arguments[2] : "";
    const std::string argument = count > 3 ? arguments[3] : "";
    const pid_t parent = getppid();
    setenv("TZ", "Test+3", 1);
    tzset();

    if (mode == "middle") {   // plays the browser; 5 is a pipe only the process below keeps
        const UniqueFd own = Ipc::openOwnProgram();
        Ipc::LaunchOptions options;
        options.program = own.get();
        options.arguments = {"below", "--child", "sleep"};
        options.environment = {"ASAN_OPTIONS=detect_leaks=0"};
        options.descriptors = {{2, 2}, {kEvents, kEvents}, {5, 5}};
        const Ipc::LaunchResult below = Ipc::launch(options);
        ::close(5);
        ::close(kEvents);
        if (below.error != Ipc::LaunchError::None) return 9;
        for (;;) pause();
    }

    Channel events(UniqueFd(kEvents), kPageEvents);
    Reporter report(events);
    PageSandbox::Options options;
    options.descriptors = kChildDescriptors;

    if (mode == "refused") {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return 1;
        options.descriptors.insert(options.descriptors.end(), {pair[0], pair[1]});
        void* secret = reinterpret_cast<void*>(std::stoull(count > 4 ? arguments[4] : "0"));
        const std::vector<Probe> probes = refusedOperations(parent, secret, pair[0]);
        if (argument == "sandbox" && !report.enter(options)) return 1;
        for (const Probe& probe : probes) {
            errno = 0;
            const long result = probe.run();
            report.line(probe.name, outcome(result, errno));
        }
        return 0;
    }
    if (mode == "works") {
        Channel rpc(UniqueFd(kRpc), kPageRpc);
        const std::vector<Task> tasks = workingOperations(&events, &rpc);
        if (!report.enter(options)) return 1;
        for (const Task& task : tasks) {
            std::string result = "works";
            try {
                task.run();
            } catch (const std::exception& error) {
                result = error.what();
            }
            report.line(task.name, result);
        }
        return 0;
    }
    if (mode == "threads") {
        std::atomic<bool> go{false};
        long early[2] = {0, 0};
        int earlyError[2] = {0, 0};
        const auto tryBoth = [](long* results, int* errors) {
            results[0] = ::open("/etc/passwd", O_RDONLY);
            errors[0] = errno;
            results[1] = ::socket(AF_INET, SOCK_STREAM, 0);
            errors[1] = errno;
        };
        std::thread before([&] {
            while (!go) std::this_thread::sleep_for(1ms);
            tryBoth(early, earlyError);
            std::this_thread::sleep_for(20s);   // the test looks at /proc while this runs, then kills us
        });
        if (!report.enter(options)) _exit(1);
        go = true;
        long late[2] = {0, 0};
        int lateError[2] = {0, 0};
        std::thread([&] { tryBoth(late, lateError); }).join();
        std::this_thread::sleep_for(100ms);
        report.line("open, earlier thread", outcome(early[0], earlyError[0]));
        report.line("socket, earlier thread", outcome(early[1], earlyError[1]));
        report.line("open, later thread", outcome(late[0], lateError[0]));
        report.line("socket, later thread", outcome(late[1], lateError[1]));
        report.line("ready", "");
        before.join();
        return 0;
    }
    if (mode == "landlock") {   // on its own, because the filter would answer first
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        const PageSandbox::LandlockResult result = PageSandbox::refuseAllWithLandlock(true);
        report.line("landlock", std::to_string(static_cast<int>(result.state)));
        report.line("landlock version", std::to_string(result.version));
        const auto attempt = [&](const char* name, long value) { report.line(name, outcome(value, errno)); };
        attempt("open", ::open("/etc/passwd", O_RDONLY));
        attempt("list", ::open("/", O_RDONLY | O_DIRECTORY));
        attempt("create", ::open("/tmp/zepra-landlock-test", O_WRONLY | O_CREAT | O_EXCL, 0600));
        attempt("exec", execl("/bin/true", "true", nullptr));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(9);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const UniqueFd tcp(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        attempt("connect", ::connect(tcp.get(), reinterpret_cast<sockaddr*>(&address), sizeof address));
        attempt("signal", ::kill(parent, 0));
        return 0;
    }
    if (mode == "obstacle") {
        if (!putInTheWay(kObstacles[std::stoul(argument)])) return 1;
        return report.enter(options) ? 0 : 1;
    }
    if (mode == "own filter in a thread") {
        std::atomic<int> step{0};
        std::thread other([&] {
            putInTheWay({"", SYS_personality, -1, EPERM, Failure::None});
            step = 1;
            while (step != 2) std::this_thread::sleep_for(1ms);
        });
        while (step != 1) std::this_thread::sleep_for(1ms);
        report.enter(options);
        step = 2;
        other.join();
        return 1;
    }
    if (mode == "open descriptor") {
        UniqueFd extra, other;
        if (argument == "file") extra.reset(::open("/etc/passwd", O_RDONLY));
        if (argument == "device") extra.reset(::open("/dev/zero", O_RDONLY));
        if (argument == "stream") {
            int pair[2];
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return 1;
            extra.reset(pair[0]);
            other.reset(pair[1]);
        }
        if (argument == "unconnected") extra.reset(::socket(AF_UNIX, SOCK_SEQPACKET, 0));
        if (argument.ends_with("memory")) {
            extra.reset(memfd_create("test", MFD_CLOEXEC | MFD_ALLOW_SEALING));
            if (ftruncate(extra.get(), 4096) != 0) return 1;
            if (argument == "surface memory") extra.reset(dup(Ipc::SharedMemory::create(4096)->fd()));
            if (argument == "font memory") extra.reset(dup(Ipc::SharedMemory::createReadOnly(std::vector<uint8_t>(9))->fd()));
        }
        if (argument == "listed file") extra.reset(::open("/etc/passwd", O_RDONLY));
        if (argument != "file") options.descriptors.push_back(extra.get());
        if (other) options.descriptors.push_back(other.get());
        report.enter(options);
        return 1;
    }
    if (mode == "device memory") {
        if (mapDevice()) report.enter(options);
        return 1;
    }
    if (mode == "meanwhile") {
        void (*action)() = [] {};
        if (argument == "opens a file") action = [] { (void)!::open("/etc/passwd", O_RDONLY); };
        if (argument == "replaces a file")
            action = [] { dup2(UniqueFd(::open("/etc/passwd", O_RDONLY | O_CLOEXEC)).get(), kRpc); };
        if (argument == "maps a device") action = [] { mapDevice(); };
        if (runMeanwhile(action)) report.enter(options);
        return 1;
    }
    if (mode == "twice") {
        options.descriptors = argument == "after a failure" ? std::vector<int>{} : kChildDescriptors;
        report.enter(options);
        options.descriptors = kChildDescriptors;
        report.enter(options);
        return 1;
    }
    if (mode == "sleep") options.descriptors.push_back(5);   // the pipe of "middle"
    if (!report.enter(options)) return 1;
    if (mode == "abort") abort();
    if (mode == "32-bit") {
        long result = 20;   // getpid there
        asm volatile("int $0x80" : "+a"(result) : : "r8", "r9", "r10", "r11", "memory");
        return 0;
    }
    if (mode == "x32") {
        syscall(0x40000000 | SYS_getpid);
        return 0;
    }
    if (mode == "sleep")
        for (;;) std::this_thread::sleep_for(1s);
    return 1;
}

// ---------------------------------------------------------------------------
// The browser's side
// ---------------------------------------------------------------------------

using Report = std::vector<std::pair<std::string, std::string>>;

std::string valueOf(const Report& report, const std::string& name) {
    for (const auto& [key, value] : report)
        if (key == name) return value;
    return "not reported";
}
Failure failureOf(const Report& report) {
    const std::string value = valueOf(report, "failure");
    return value == "not reported" ? Failure::NotEntered : static_cast<Failure>(std::stoi(value));
}

class Child {
public:
    explicit Child(std::vector<std::string> arguments, int extra = -1) {
        static const UniqueFd program = Ipc::openOwnProgram();
        UniqueFd ends[4];
        int errors[2] = {-1, -1};
        EXPECT_TRUE(Channel::makePair(ends[0], ends[1]) && Channel::makePair(ends[2], ends[3]));
        EXPECT_EQ(pipe2(errors, O_CLOEXEC | O_NONBLOCK), 0);
        errors_.reset(errors[0]);
        const UniqueFd writing(errors[1]);
        events = std::make_unique<Channel>(std::move(ends[0]), kBrowserEvents);
        rpc = std::make_unique<Channel>(std::move(ends[2]), kBrowserRpc);
        Ipc::LaunchOptions options;
        options.program = program.get();
        options.arguments = {"zepra-sandbox-child", "--child"};
        options.arguments.insert(options.arguments.end(), arguments.begin(), arguments.end());
        // Leak checks at exit start a tracer process, which the sandbox refuses
        options.environment = {"ASAN_OPTIONS=detect_leaks=0"};
        options.descriptors = {{writing.get(), 2}, {ends[1].get(), kEvents}, {ends[3].get(), kRpc}};
        if (extra >= 0) options.descriptors.push_back({extra, 5});
        Ipc::LaunchResult result = Ipc::launch(options);
        EXPECT_EQ(result.error, Ipc::LaunchError::None) << describe(result.error) << " " << strerror(result.errorNumber);
        process = std::move(result.process);
    }

    // Everything the child reports until it ends, or until it reports `last`
    Report read(const std::string& last = {}) {
        Report report;
        const auto end = std::chrono::steady_clock::now() + 60s;
        Ipc::Message message;
        for (;;) {
            const Ipc::ReceiveResult result = events->receive(message);
            if (result == Ipc::ReceiveResult::Message) {
                Ipc::Reader reader(message.payload);
                std::string name = reader.string(1000), value = reader.string(4000);
                EXPECT_TRUE(reader.finished());
                report.emplace_back(std::move(name), std::move(value));
                if (!last.empty() && report.back().first == last) return report;
            } else if (result != Ipc::ReceiveResult::Empty || std::chrono::steady_clock::now() > end) {
                EXPECT_EQ(result, Ipc::ReceiveResult::Closed) << events->violation();
                return report;
            }
            answerRequests();
            rpc->flush();   // answers that did not fit in the socket at once
            const short wanted = rpc->wantsWrite() ? POLLIN | POLLOUT : POLLIN;
            pollfd wait[] = {{events->fd(), POLLIN, 0}, {rpc->fd(), wanted, 0}};
            ::poll(wait, rpc->closed() ? 1 : 2, 100);
        }
    }

    std::string errorOutput() {
        std::string text(16'384, '\0');
        const ssize_t size = ::read(errors_.get(), text.data(), text.size());
        text.resize(size > 0 ? static_cast<size_t>(size) : 0);
        return text;
    }

    Ipc::ChildProcess process;
    std::unique_ptr<Channel> events, rpc;

private:
    void answerRequests() {
        Ipc::Message message;
        while (rpc->receive(message) == Ipc::ReceiveResult::Message) {
            Ipc::RpcRequests::Request request;
            ASSERT_EQ(requests_.accept(std::move(message), request), Ipc::RpcRequests::Accept::Ok);
            requests_.answer(*rpc, request.id, Ipc::RpcStatus::Ok, request.body);
        }
    }
    Ipc::RpcRequests requests_{16};
    UniqueFd errors_;
};

// Runs a seccomp program the way the kernel does, for the few instructions we use
uint32_t runFilter(const std::vector<sock_filter>& code, const seccomp_data& data) {
    uint32_t value = 0;
    for (size_t at = 0; at < code.size(); ++at) {
        const sock_filter& step = code[at];
        switch (step.code) {
            case BPF_LD | BPF_W | BPF_ABS:
                std::memcpy(&value, reinterpret_cast<const char*>(&data) + step.k, sizeof value);
                break;
            case BPF_ALU | BPF_AND | BPF_K: value &= step.k; break;
            case BPF_JMP | BPF_JEQ | BPF_K: at += value == step.k ? step.jt : step.jf; break;
            case BPF_JMP | BPF_JGT | BPF_K: at += value > step.k ? step.jt : step.jf; break;
            case BPF_JMP | BPF_JSET | BPF_K: at += (value & step.k) ? step.jt : step.jf; break;
            case BPF_RET | BPF_K: return step.k;
            default: ADD_FAILURE() << "unknown instruction " << step.code; return 0;
        }
    }
    ADD_FAILURE() << "ran past the end";
    return 0;
}

constexpr pid_t kSelf = 4321;

uint32_t decide(long call, std::initializer_list<uint64_t> arguments = {}, uint32_t arch = AUDIT_ARCH_X86_64) {
    static const std::vector<sock_filter> filter = PageSandbox::pageProcessFilter(kSelf);
    seccomp_data data{};
    data.nr = static_cast<int>(call);
    data.arch = arch;
    size_t at = 0;
    for (uint64_t one : arguments) data.args[at++] = one;
    return runFilter(filter, data);
}
constexpr uint32_t kAllowed = SECCOMP_RET_ALLOW;
constexpr uint32_t refusedWith(int error) { return SECCOMP_RET_ERRNO | static_cast<uint32_t>(error); }

} // namespace

// ---------------------------------------------------------------------------
// The filter on its own
// ---------------------------------------------------------------------------

TEST(PageSandboxFilter, AllowsThisListAndNothingElse) {
    // A call added to the filter must be added here too, on purpose
    const std::set<long> always = {
        SYS_set_robust_list, 334 /* rseq */, SYS_sched_yield, SYS_gettid, SYS_exit, SYS_exit_group,
        SYS_munmap, SYS_mprotect, SYS_mremap, SYS_brk,
        SYS_read, SYS_write, SYS_readv, SYS_writev, SYS_pread64, SYS_pwrite64, SYS_lseek, SYS_close, SYS_fstat, SYS_dup,
        SYS_poll, SYS_ppoll, SYS_eventfd2, SYS_shutdown,
        SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn, SYS_sigaltstack, SYS_restart_syscall,
        SYS_nanosleep, SYS_gettimeofday, SYS_time,
        SYS_getpid, SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid, SYS_getrandom, SYS_uname, SYS_sysinfo, SYS_getcpu};
    const std::set<long> withSomeArguments = {
        SYS_futex, SYS_clone, SYS_sched_getaffinity, SYS_mmap, SYS_madvise, SYS_fcntl, SYS_sendto, SYS_recvfrom,
        SYS_recvmsg, SYS_tgkill, SYS_clock_gettime, SYS_clock_getres, SYS_clock_nanosleep, SYS_prlimit64,
        SYS_getrusage, SYS_prctl};
    const std::set<long> missing = {435, 449, 454, 455, 456, 471};   // clone3 and newer futex and rseq calls
    for (long call = 0; call < 2048; ++call) {
        const uint64_t odd = 0xFFFFFFFFFFFFFFFF;
        const uint32_t answer = decide(call, {odd, odd, odd, odd, odd, odd});
        const uint32_t expected = always.contains(call) ? kAllowed
                                  : missing.contains(call) || call > 471 ? refusedWith(ENOSYS)
                                                                         : refusedWith(EPERM);
        if (withSomeArguments.contains(call)) EXPECT_NE(answer, kAllowed) << call;
        else EXPECT_EQ(answer, expected) << call;
    }
}

TEST(PageSandboxFilter, OtherKindsOfCallsEndTheProcess) {
    EXPECT_EQ(decide(SYS_getpid), kAllowed);
    EXPECT_EQ(decide(20, {}, AUDIT_ARCH_I386), SECCOMP_RET_KILL_PROCESS);
    EXPECT_EQ(decide(SYS_getpid, {}, AUDIT_ARCH_AARCH64), SECCOMP_RET_KILL_PROCESS);
    EXPECT_EQ(decide(0x40000000 | SYS_getpid), SECCOMP_RET_KILL_PROCESS);
    EXPECT_EQ(decide(-1), SECCOMP_RET_KILL_PROCESS);
}

TEST(PageSandboxFilter, Arguments) {
    const uint64_t thread = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
                            CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    EXPECT_EQ(decide(SYS_clone, {thread}), kAllowed);
    for (int bit = 0; bit < 32; ++bit) EXPECT_EQ(decide(SYS_clone, {thread ^ (1ULL << bit)}), refusedWith(EPERM)) << bit;

    for (long call : {SYS_sched_getaffinity, SYS_tgkill}) EXPECT_EQ(decide(call, {kSelf}), kAllowed);
    EXPECT_EQ(decide(SYS_sched_getaffinity, {0}), kAllowed);
    EXPECT_EQ(decide(SYS_sched_getaffinity, {kSelf + 1}), refusedWith(ENOSYS));
    for (uint64_t pid : {uint64_t{0}, uint64_t{1}, uint64_t{kSelf + 1}, ~uint64_t{0}})
        EXPECT_EQ(decide(SYS_tgkill, {pid, kSelf, 9}), refusedWith(EPERM));

    EXPECT_EQ(decide(SYS_prlimit64, {0, RLIMIT_NOFILE, 0, 0x1000}), kAllowed);
    EXPECT_EQ(decide(SYS_prlimit64, {kSelf, RLIMIT_NOFILE, 0, 0x1000}), kAllowed);
    EXPECT_EQ(decide(SYS_prlimit64, {0, RLIMIT_NOFILE, 0x1000, 0}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_prlimit64, {0, RLIMIT_NOFILE, 0x100000000, 0}), refusedWith(EPERM)) << "upper half of a pointer";
    EXPECT_EQ(decide(SYS_prlimit64, {1, RLIMIT_NOFILE, 0, 0x1000}), refusedWith(EPERM));

    EXPECT_EQ(decide(SYS_sendto, {3, 1, 1, MSG_DONTWAIT | MSG_NOSIGNAL, 0, 0}), kAllowed);
    EXPECT_EQ(decide(SYS_sendto, {3, 1, 1, 0, 0x1000, 16}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_sendto, {3, 1, 1, 0, 0x100000000, 16}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_sendto, {3, 1, 1, 0, 0, 16}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_sendto, {3, 1, 1, MSG_OOB, 0, 0}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_recvmsg, {3, 1, MSG_DONTWAIT | MSG_CMSG_CLOEXEC}), kAllowed);
    EXPECT_EQ(decide(SYS_recvmsg, {3, 1, MSG_ERRQUEUE}), refusedWith(EPERM));

    EXPECT_EQ(decide(SYS_fcntl, {3, F_DUPFD_CLOEXEC, 0}), kAllowed);
    EXPECT_EQ(decide(SYS_fcntl, {3, F_SETFL, O_RDWR | O_NONBLOCK}), kAllowed);
    EXPECT_EQ(decide(SYS_fcntl, {3, F_SETFL, O_ASYNC}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_fcntl, {3, F_SETFL, O_DIRECT}), refusedWith(EPERM));
    for (uint64_t command : {F_SETOWN, F_SETSIG, F_SETLK, F_SETLEASE, F_NOTIFY, F_SETPIPE_SZ, F_ADD_SEALS, F_SETOWN_EX})
        EXPECT_EQ(decide(SYS_fcntl, {3, command, 0}), refusedWith(EPERM)) << command;

    for (uint64_t operation : {FUTEX_WAIT, FUTEX_WAKE, FUTEX_REQUEUE, FUTEX_CMP_REQUEUE, FUTEX_WAKE_OP,
                               FUTEX_WAIT_BITSET, FUTEX_WAKE_BITSET}) {
        EXPECT_EQ(decide(SYS_futex, {1, operation}), kAllowed);
        EXPECT_EQ(decide(SYS_futex, {1, operation | FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME}), kAllowed);
    }
    for (uint64_t operation : {FUTEX_LOCK_PI, FUTEX_UNLOCK_PI, FUTEX_TRYLOCK_PI, FUTEX_WAIT_REQUEUE_PI,
                               FUTEX_CMP_REQUEUE_PI, FUTEX_LOCK_PI2, FUTEX_FD})
        EXPECT_EQ(decide(SYS_futex, {1, operation | FUTEX_PRIVATE_FLAG}), refusedWith(ENOSYS));

    EXPECT_EQ(decide(SYS_clock_gettime, {CLOCK_MONOTONIC}), kAllowed);
    EXPECT_EQ(decide(SYS_clock_gettime, {static_cast<uint64_t>(-14)}), refusedWith(EINVAL));
    EXPECT_EQ(decide(SYS_getrusage, {RUSAGE_SELF}), kAllowed);
    EXPECT_EQ(decide(SYS_getrusage, {static_cast<uint64_t>(RUSAGE_CHILDREN)}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_mmap, {0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS}), kAllowed);
    EXPECT_EQ(decide(SYS_mmap, {0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB}), refusedWith(EPERM));
    EXPECT_EQ(decide(SYS_mmap, {0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_GROWSDOWN}), refusedWith(EPERM));
    for (uint64_t option : {PR_SET_DUMPABLE, PR_SET_PDEATHSIG, PR_SET_SECCOMP, PR_SET_MM, PR_SET_NO_NEW_PRIVS})
        EXPECT_EQ(decide(SYS_prctl, {option, 1}), refusedWith(EPERM)) << option;
}

// ---------------------------------------------------------------------------
// In real children
// ---------------------------------------------------------------------------

TEST(PageSandbox, RefusesEveryListedOperation) {
    // Lets children attach where Yama would refuse, so that the child without
    // the sandbox shows what the sandbox is good for
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    const std::string secret = std::to_string(reinterpret_cast<uintptr_t>(g_secret));
    Report reports[2];
    size_t at = 0;
    for (const char* kind : {"sandbox", "none"}) {
        Child child({"refused", kind, secret});
        reports[at++] = child.read();
        const auto status = child.process.waitFor(20s);
        ASSERT_TRUE(status);
        EXPECT_TRUE(status->known && !status->signaled && status->code == 0)
            << kind << ": " << (status->signaled ? "signal " : "code ") << status->code << "\n" << child.errorOutput();
    }
    prctl(PR_SET_PTRACER, 0, 0, 0, 0);
    ASSERT_EQ(failureOf(reports[0]), Failure::None)
        << describe(failureOf(reports[0])) << ", errno " << valueOf(reports[0], "errno") << ", " << valueOf(reports[0], "detail");

    // A container has a filter of its own that refuses some of these
    const bool filtered = prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2;
    size_t proven = 0;
    std::string notProven;
    const std::vector<Probe> probes = refusedOperations(1, nullptr, -1);   // for the names
    for (const Probe& probe : probes) {
        SCOPED_TRACE(probe.name);
        const std::string inside = valueOf(reports[0], probe.name), outside = valueOf(reports[1], probe.name);
        EXPECT_EQ(inside, "errno " + std::to_string(probe.refusal));
        EXPECT_NE(outside, "not reported");
        if (inside != outside) {
            ++proven;
        } else {
            EXPECT_TRUE(probe.mayBeRefusedAnyway || filtered) << "without the sandbox: " << outside;
            notProven += std::string("\n  ") + probe.name;
        }
    }
    std::cout << proven << " of " << probes.size() << " operations are refused by the sandbox and not without it\n";
    if (!notProven.empty()) std::cout << "This system refuses these to every program:" << notProven << "\n";
}

TEST(PageSandbox, WhatAPageNeedsStillWorks) {
    Child child({"works"});
    auto surface = Ipc::SharedMemory::create(1920 * 1080 * 4);
    const auto font = Ipc::SharedMemory::createReadOnly(std::vector<uint8_t>{'f', 'o', 'n', 't'});
    ASSERT_TRUE(surface && font);
    ASSERT_EQ(child.events->send(MessageType::SurfaceBuffer,
                                 Ipc::Writer().u32(static_cast<uint32_t>(surface->size())).payload(), surface->fd()),
              Ipc::SendResult::Sent);
    ASSERT_EQ(child.events->send(MessageType::FontData, Ipc::Writer().u32(4).payload(), font->fd()), Ipc::SendResult::Sent);
    const Report report = child.read();
    ASSERT_EQ(failureOf(report), Failure::None) << valueOf(report, "detail");
    size_t tasks = 0;
    for (const Task& task : workingOperations(nullptr, nullptr)) {
        EXPECT_EQ(valueOf(report, task.name), "works") << task.name << "\n" << child.errorOutput();
        ++tasks;
    }
    EXPECT_GT(tasks, 10u);
    EXPECT_EQ(surface->data()[surface->size() - 1], 0x5A);
    const auto status = child.process.waitFor(20s);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->known && !status->signaled && status->code == 0) << status->code << "\n" << child.errorOutput();
}

TEST(PageSandbox, CoversEveryThreadAndShowsFromOutside) {
    Child child({"threads"});
    const Report report = child.read("ready");
    ASSERT_EQ(failureOf(report), Failure::None) << valueOf(report, "detail");
    for (const char* name : {"open, earlier thread", "socket, earlier thread", "open, later thread", "socket, later thread"})
        EXPECT_EQ(valueOf(report, name), "errno " + std::to_string(EPERM)) << name;
    const int version = std::stoi(valueOf(report, "landlock version"));
    const LandlockState expected = version == 0  ? LandlockState::Unsupported
                                   : version < 8 ? LandlockState::NewThreadsOnly
                                                 : LandlockState::AllThreads;
    EXPECT_EQ(valueOf(report, "landlock"), std::to_string(static_cast<int>(expected)));
    std::cout << "Landlock version " << version << ": " << describe(expected) << "\n";

    const std::string folder = "/proc/" + std::to_string(child.process.pid());
    size_t threads = 0;
    for (const auto& task : std::filesystem::directory_iterator(folder + "/task")) {
        std::stringstream status;
        status << std::ifstream(task.path() / "status").rdbuf();
        EXPECT_NE(status.str().find("\nSeccomp:\t2\n"), std::string::npos) << status.str();
        EXPECT_NE(status.str().find("\nNoNewPrivs:\t1\n"), std::string::npos) << status.str();
        ++threads;
    }
    EXPECT_GE(threads, 2u);
    std::stringstream limits;
    limits << std::ifstream(folder + "/limits").rdbuf();
    const auto limit = [&](const std::string& name) {
        const size_t at = limits.str().find(name);
        std::istringstream line(at == std::string::npos ? "" : limits.str().substr(at + name.size()));
        std::string soft, hard;
        line >> soft >> hard;
        return soft + " " + hard;
    };
    EXPECT_EQ(limit("Max core file size"), "0 0");
    EXPECT_EQ(limit("Max open files"), "64 64");
    // Not dumpable: other programs of the same user cannot read its memory
    if (geteuid() != 0) {
        const UniqueFd memory(::open((folder + "/mem").c_str(), O_RDONLY | O_CLOEXEC));
        EXPECT_FALSE(memory);
        EXPECT_EQ(errno, EACCES);
    }
}

TEST(PageSandbox, LandlockRefusesOnItsOwn) {
    Child child({"landlock"});
    const Report report = child.read();
    const int version = std::stoi(valueOf(report, "landlock version"));
    if (version == 0) {
        EXPECT_EQ(valueOf(report, "landlock"), std::to_string(static_cast<int>(LandlockState::Unsupported)));
        GTEST_SKIP() << "this kernel has no Landlock";
    }
    EXPECT_EQ(valueOf(report, "landlock"), std::to_string(static_cast<int>(LandlockState::AllThreads)));
    for (const char* name : {"open", "list", "create", "exec"})
        EXPECT_EQ(valueOf(report, name), "errno " + std::to_string(EACCES)) << name;
    if (version >= 4) {
        EXPECT_EQ(valueOf(report, "connect"), "errno " + std::to_string(EACCES));
    }
    if (version >= 6) {
        EXPECT_EQ(valueOf(report, "signal"), "errno " + std::to_string(EPERM));
    }
}

TEST(PageSandbox, OtherKindsOfCallsEndTheProcess) {
    for (const char* kind : {"32-bit", "x32"}) {
        SCOPED_TRACE(kind);
        Child child({kind});
        EXPECT_EQ(failureOf(child.read()), Failure::None);
        const auto status = child.process.waitFor(20s);
        ASSERT_TRUE(status);
        EXPECT_TRUE(status->signaled);
        EXPECT_EQ(status->code, SIGSYS);
    }
}

TEST(PageSandbox, AbortEndsTheProcess) {
    Child child({"abort"});
    EXPECT_EQ(failureOf(child.read()), Failure::None);
    const auto status = child.process.waitFor(20s);
    ASSERT_TRUE(status);
    EXPECT_TRUE(status->signaled);
    EXPECT_EQ(status->code, SIGABRT);
}

TEST(PageSandbox, DiesWithTheBrowser) {
    int ends[2];
    ASSERT_EQ(pipe2(ends, O_CLOEXEC), 0);
    const UniqueFd reading(ends[0]);
    UniqueFd writing(ends[1]);
    Child middle({"middle"}, writing.get());
    writing.reset();
    // The report comes from the process below, which is in the sandbox then
    const Report report = middle.read("landlock version");
    ASSERT_EQ(failureOf(report), Failure::None) << valueOf(report, "detail") << middle.errorOutput();
    pollfd wait{reading.get(), POLLIN, 0};
    ASSERT_EQ(::poll(&wait, 1, 100), 0) << "alive while its parent lives";
    middle.process.kill();
    ASSERT_EQ(::poll(&wait, 1, 20'000), 1);
    EXPECT_TRUE(wait.revents & POLLHUP);
}

// ---------------------------------------------------------------------------
// When it cannot be applied
// ---------------------------------------------------------------------------

TEST(PageSandboxFailure, EveryStepThatFailsIsNamed) {
    size_t at = 0;
    for (const Obstacle& obstacle : kObstacles) {
        SCOPED_TRACE(obstacle.name);
        Child child({"obstacle", std::to_string(at++)});
        const Report report = child.read();
        EXPECT_EQ(failureOf(report), obstacle.expected) << describe(failureOf(report));
        const auto status = child.process.waitFor(20s);
        ASSERT_TRUE(status);
        EXPECT_EQ(status->code, obstacle.expected == Failure::None ? 0 : 1) << child.errorOutput();
        if (obstacle.expected == Failure::None) {
            EXPECT_EQ(valueOf(report, "landlock"), std::to_string(static_cast<int>(LandlockState::Unsupported)));
        }
    }
}

TEST(PageSandboxFailure, AThreadWithItsOwnFilter) {
    Child child({"own filter in a thread"});
    const Report report = child.read();
    EXPECT_EQ(failureOf(report), Failure::ThreadNotCovered) << describe(failureOf(report));
    EXPECT_TRUE(valueOf(report, "detail").starts_with("thread "));
}

TEST(PageSandboxFailure, OpenDescriptorsAndDevices) {
    const std::pair<const char*, Failure> cases[] = {{"file", Failure::UnexpectedDescriptor},
                                                     {"device", Failure::DeviceDescriptor},
                                                     {"stream", Failure::SocketDescriptor},
                                                     {"unconnected", Failure::SocketDescriptor},
                                                     {"unsealed memory", Failure::WritableFile},
                                                     {"surface memory", Failure::WritableFile},
                                                     {"font memory", Failure::None},
                                                     {"listed file", Failure::None}};
    for (const auto& [kind, expected] : cases) {
        Child child({"open descriptor", kind});
        const Report report = child.read();
        EXPECT_EQ(failureOf(report), expected) << kind << ": " << describe(failureOf(report));
        EXPECT_EQ(valueOf(report, "detail").empty(), expected == Failure::None) << kind;
    }
    Child child({"device memory"});
    const Report report = child.read();
    EXPECT_EQ(failureOf(report), Failure::DeviceMapping) << valueOf(report, "detail");
}

TEST(PageSandboxFailure, WhatAThreadOpensMeanwhileIsFound) {
    const std::pair<const char*, Failure> cases[] = {{"nothing", Failure::None},
                                                     {"opens a file", Failure::UnexpectedDescriptor},
                                                     {"replaces a file", Failure::UnexpectedDescriptor},
                                                     {"maps a device", Failure::DeviceMapping}};
    for (const auto& [kind, expected] : cases) {
        Child child({"meanwhile", kind});
        const Report report = child.read();
        EXPECT_EQ(failureOf(report), expected) << kind << ": " << describe(failureOf(report)) << ", "
                                               << valueOf(report, "detail") << "\n" << child.errorOutput();
    }
}

TEST(PageSandboxFailure, SecondCallIsRefused) {
    for (const char* kind : {"after success", "after a failure"}) {
        Child child({"twice", kind});
        const Report report = child.read();
        std::vector<std::string> failures;
        for (const auto& [name, value] : report)
            if (name == "failure") failures.push_back(value);
        ASSERT_EQ(failures.size(), 2u) << kind;
        EXPECT_EQ(failures[0] == "0", std::string(kind) == "after success");
        EXPECT_EQ(failures[1], std::to_string(static_cast<int>(Failure::AlreadyEntered)));
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--child") _exit(runChild(argc, argv));
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
