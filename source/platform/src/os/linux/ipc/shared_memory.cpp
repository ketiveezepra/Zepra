// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file shared_memory.cpp
 * @brief Sealed memfds
 */

#include "shared_memory.hpp"

#include <fcntl.h>
#include <sys/mman.h>

#include <cerrno>

namespace Zepra::Ipc {

namespace {

constexpr int kSizeSeals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

UniqueFd newMemory(size_t size) {
    constexpr unsigned kNoExecSeal = 0x0008U;   // MFD_NOEXEC_SEAL, Linux 6.3
    constexpr unsigned kFlags = MFD_CLOEXEC | MFD_ALLOW_SEALING;
    UniqueFd fd(memfd_create("zepra-page", kFlags | kNoExecSeal));
    if (!fd && errno == EINVAL) fd.reset(memfd_create("zepra-page", kFlags));
    if (fd && ftruncate(fd.get(), static_cast<off_t>(size)) != 0) fd.reset();
    return fd;
}

} // namespace

std::optional<SharedMemory> SharedMemory::create(size_t size) {
    if (size == 0 || size > kMaxSharedMemory) return std::nullopt;
    UniqueFd fd = newMemory(size);
    if (!fd || fcntl(fd.get(), F_ADD_SEALS, kSizeSeals) != 0) return std::nullopt;
    return map(std::move(fd), size, Access::ReadWrite);
}

std::optional<SharedMemory> SharedMemory::createReadOnly(std::span<const uint8_t> data) {
    if (data.empty() || data.size() > kMaxSharedMemory) return std::nullopt;
    UniqueFd fd = newMemory(data.size());
    if (!fd) return std::nullopt;
    for (size_t done = 0; done < data.size();) {
        const ssize_t wrote = pwrite(fd.get(), data.data() + done, data.size() - done, static_cast<off_t>(done));
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return std::nullopt;
        done += static_cast<size_t>(wrote);
    }
    if (fcntl(fd.get(), F_ADD_SEALS, kSizeSeals | F_SEAL_WRITE) != 0) return std::nullopt;
    return map(std::move(fd), data.size(), Access::ReadOnly);
}

std::optional<SharedMemory> SharedMemory::map(UniqueFd fd, size_t size, Access access) {
    if (!fd || size == 0 || size > kMaxSharedMemory) return std::nullopt;
    // lseek(), not fstat(): glibc may turn fstat() into newfstatat(), which
    // the page sandbox refuses because it also takes paths
    if (lseek(fd.get(), 0, SEEK_END) != static_cast<off_t>(size)) return std::nullopt;
    const int needed = kSizeSeals | (access == Access::ReadOnly ? F_SEAL_WRITE : 0);
    const int seals = fcntl(fd.get(), F_GET_SEALS);
    if (seals < 0 || (seals & needed) != needed) return std::nullopt;

    const bool writable = access == Access::ReadWrite;
    void* data = mmap(nullptr, size, writable ? PROT_READ | PROT_WRITE : PROT_READ,
                      writable ? MAP_SHARED : MAP_PRIVATE, fd.get(), 0);
    if (data == MAP_FAILED) return std::nullopt;
    SharedMemory memory;
    memory.fd_ = std::move(fd);
    memory.data_ = static_cast<uint8_t*>(data);
    memory.size_ = size;
    return memory;
}

SharedMemory::~SharedMemory() {
    if (data_) munmap(data_, size_);
}

} // namespace Zepra::Ipc
