// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file web_storage.cpp
 * @brief Storage areas for localStorage/sessionStorage (see web_storage.hpp)
 */

#include "scripting/web_storage.hpp"

#include "scripting/webcrypto_algorithms.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>
#include <utility>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Zepra::WebCore {

namespace fs = std::filesystem;

namespace {

constexpr const char* kFileHeader = "zepra-localstorage 1\n";

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

}  // namespace

// ----------------------------------------------------------------------------
// StorageArea
// ----------------------------------------------------------------------------

std::optional<std::string> StorageArea::getItem(const std::string& key) const {
    const std::string* value = find(key);
    return value ? std::optional<std::string>(*value) : std::nullopt;
}

const std::string* StorageArea::find(const std::string& key) const {
    auto it = values_.find(key);
    return it == values_.end() ? nullptr : &it->second;
}

bool StorageArea::setItem(const std::string& key, const std::string& value) { return put(key, value, kMaxItems); }

bool StorageArea::put(const std::string& key, const std::string& value, size_t maxItems) {
    auto it = values_.find(key);
    size_t used = used_;
    if (it != values_.end()) {
        if (it->second == value) return true;
        used -= key.size() + it->second.size();
    } else if (order_.size() >= maxItems) {
        return false;
    }
    used += key.size() + value.size();
    if (used > quota_) return false;
    if (it == values_.end()) {
        order_.push_back(key);
        values_.emplace(key, value);
    } else {
        it->second = value;
    }
    used_ = used;
    dirty = true;
    return true;
}

void StorageArea::removeItem(const std::string& key) {
    auto it = values_.find(key);
    if (it == values_.end()) return;
    used_ -= key.size() + it->second.size();
    values_.erase(it);
    order_.erase(std::find(order_.begin(), order_.end(), key));
    dirty = true;
}

void StorageArea::clear() {
    if (order_.empty()) return;
    order_.clear();
    values_.clear();
    used_ = 0;
    dirty = true;
}

std::optional<std::string> StorageArea::key(size_t index) const {
    if (index >= order_.size()) return std::nullopt;
    return order_[index];
}

std::string StorageArea::serialize() const {
    std::string out = kFileHeader;
    for (const std::string& key : order_) {
        const std::string& value = values_.at(key);
        out += std::to_string(key.size()) + ":" + key;
        out += std::to_string(value.size()) + ":" + value;
    }
    return out;
}

std::optional<StorageArea> StorageArea::deserialize(const std::string& bytes, size_t quota) {
    const std::string header = kFileHeader;
    if (bytes.compare(0, header.size(), header) != 0) return std::nullopt;
    size_t pos = header.size();
    auto field = [&](std::string& out) {
        size_t colon = bytes.find(':', pos);
        if (colon == std::string::npos || colon == pos || colon - pos > 12) return false;
        size_t length = 0;
        for (size_t i = pos; i < colon; i++) {
            if (!std::isdigit(static_cast<unsigned char>(bytes[i]))) return false;
            length = length * 10 + static_cast<size_t>(bytes[i] - '0');
        }
        if (length > bytes.size() - colon - 1) return false;
        out = bytes.substr(colon + 1, length);
        pos = colon + 1 + length;
        return true;
    };
    StorageArea area(quota);
    while (pos < bytes.size()) {
        std::string key, value;
        if (!field(key) || !field(value)) return std::nullopt;
        // A file over the quota (it was raised by hand, or shrank) keeps what fits
        area.put(key, value, bytes.size());
    }
    area.dirty = false;
    return area;
}

// ----------------------------------------------------------------------------
// Origins
// ----------------------------------------------------------------------------

std::string storageOriginOf(const std::string& url) {
    size_t colon = url.find(':');
    if (colon == std::string::npos || colon == 0) return "";
    std::string scheme = lower(url.substr(0, colon));
    for (char c : scheme) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.') return "";
    }
    // Each local file is an origin of its own (an opaque origin per path): a
    // downloaded page must not read what other local pages stored
    if (scheme == "file") {
        size_t pathStart = url.compare(colon, 3, "://") == 0 ? colon + 3 : colon + 1;
        size_t end = url.find_first_of("?#", pathStart);
        return "file://" + url.substr(pathStart, end == std::string::npos ? std::string::npos : end - pathStart);
    }
    if (url.compare(colon, 3, "://") != 0) return "";   // about:, data:, javascript:, blob:
    size_t start = colon + 3;
    size_t end = url.find_first_of("/?#", start);
    std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    // Leave out credentials
    if (size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    authority = lower(authority);
    if (authority.empty()) return "";
    // A default port is the same origin as none
    std::string host = authority, port;
    size_t portColon = authority.rfind(':');
    if (portColon != std::string::npos && authority.find(']', portColon) == std::string::npos) {
        host = authority.substr(0, portColon);
        port = authority.substr(portColon + 1);
    }
    if ((scheme == "http" && port == "80") || (scheme == "https" && port == "443")) port.clear();
    return scheme + "://" + host + (port.empty() ? "" : ":" + port);
}

// ----------------------------------------------------------------------------
// LocalStorageStore
// ----------------------------------------------------------------------------

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kMaxFileName = 200;   // (255 bytes are allowed; ".localstorage.tmp" comes after it)

/// The file names of a storage key; the same twice for one that is not long
struct FilesOf {
    fs::path whole;   // as it was always written before names were shortened
    fs::path shortened;
    /// The one to read and write
    const fs::path& inUse() const {
        std::error_code ec;
        return fs::exists(whole, ec) ? whole : shortened;
    }
};

/// "https://a.test:8080" -> "https%3A%2F%2Fa.test%3A8080.localstorage": a
/// file name on every platform that no other key maps to. A long one ends in
/// '~', which nothing else has, and the key's SHA-256.
FilesOf filesFor(const std::string& directory, const std::string& key) {
    static const char kHex[] = "0123456789ABCDEF";
    static const char kEnding[] = ".localstorage";
    std::string name;
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            name += static_cast<char>(c);
        } else {
            name += '%';
            name += kHex[c >> 4];
            name += kHex[c & 15];
        }
    }
    const fs::path whole = fs::path(directory) / (name + kEnding);
    if (name.size() <= kMaxFileName) return {whole, whole};
    const auto digest = WebCrypto::digest(WebCrypto::Hash::Sha256, {key.begin(), key.end()});
    name.resize(kMaxFileName - 1 - 2 * digest.size());
    name += '~';
    for (const uint8_t byte : digest) {
        name += kHex[byte >> 4];
        name += kHex[byte & 15];
    }
    return {whole, fs::path(directory) / (name + kEnding)};
}

/// Where a file that could not be read as an area is put aside
fs::path asideOf(fs::path file) {
    file += ".bad";
    return file;
}

/// How long to wait after the last try to write an area
Clock::duration pauseAfter(int failures) {
    return std::chrono::seconds(failures > 5 ? 60 : 1 << failures);
}

}  // namespace

void LocalStorageStore::load(const std::string& key, Entry& entry) const {
    const fs::path path = filesFor(directory_, key).inUse();
    std::error_code ec;
    const fs::file_status status = fs::status(path, ec);
    if (status.type() == fs::file_type::not_found) return;
    std::string bytes;
    std::ifstream in;
    if (fs::is_regular_file(status)) in.open(path, std::ios::binary);
    char part[16384];
    while (in.is_open() && (in.read(part, sizeof(part)), in.gcount() > 0)) bytes.append(part, static_cast<size_t>(in.gcount()));
    if (!in.is_open() || in.bad()) {
        entry.keepsFile = true;
        std::cerr << "[Storage] cannot read the localStorage of " << key << ": what it stores now is not kept" << std::endl;
        return;
    }
    if (auto area = StorageArea::deserialize(bytes)) {
        entry.area = std::move(*area);
        return;
    }
    fs::rename(path, asideOf(path), ec);
    entry.keepsFile = static_cast<bool>(ec);
    std::cerr << "[Storage] damaged localStorage file for " << key << ", starting empty" << std::endl;
}

bool LocalStorageStore::write(const std::string& key, Entry& entry) const {
    std::error_code ec;
    if (fs::create_directories(directory_, ec))
        fs::permissions(directory_, fs::perms::owner_all, fs::perm_options::replace, ec);
    const fs::path path = filesFor(directory_, key).inUse();
    fs::path temp = path;
    temp += ".tmp";
    {
        const std::string bytes = entry.area.serialize();
#ifdef _WIN32
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) return false;
#else
        // Readable by the user only: other local accounts must not see site data
        int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        ::fchmod(fd, 0600);
        size_t off = 0;
        while (off < bytes.size()) {
            ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
            if (n <= 0) {
                ::close(fd);
                fs::remove(temp, ec);
                return false;
            }
            off += static_cast<size_t>(n);
        }
        ::close(fd);
#endif
    }
    // Replace in one step: a crash mid-write leaves the old file
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        fs::rename(temp, path, ec);
        if (ec) return false;
    }
    entry.area.dirty = false;
    return true;
}

void LocalStorageStore::setDirectory(const std::string& directory) {
    flush(true, nullptr);
    directory_ = directory;
    areas_.clear();
}

StorageArea& LocalStorageStore::areaOf(const std::string& key) {
    const auto [it, made] = areas_.try_emplace(key);
    if (made && !directory_.empty()) load(key, it->second);
    return it->second.area;
}

void LocalStorageStore::clear(const std::string& key) {
    areaOf(key).clear();
    Entry& entry = areas_.at(key);
    if (std::exchange(entry.keepsFile, false)) entry.area.dirty = true;
    if (directory_.empty()) return;
    const FilesOf files = filesFor(directory_, key);
    std::error_code ec;
    fs::remove(asideOf(files.whole), ec);
    fs::remove(asideOf(files.shortened), ec);
}

void LocalStorageStore::flush(bool force, const std::function<bool(const std::string& key)>& inUse) {
    if (directory_.empty()) return;
    const auto now = Clock::now();
    for (auto it = areas_.begin(); it != areas_.end();) {
        auto& [key, entry] = *it;
        if (entry.area.dirty && !entry.keepsFile &&
            (force || entry.lastTry == Clock::time_point{} || now - entry.lastTry >= pauseAfter(entry.failures))) {
            entry.lastTry = now;
            entry.failures = write(key, entry) ? 0 : entry.failures + 1;
            if (entry.failures) std::cerr << "[Storage] could not write localStorage for " << key << std::endl;
        }
        const bool stays = entry.area.dirty || !inUse || inUse(key);
        it = stays ? std::next(it) : areas_.erase(it);
    }
}

} // namespace Zepra::WebCore
