// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file http_cache_glue.cpp
 * @brief The browser's HTTP cache (see http_cache_glue.hpp)
 */

#include "http_cache_glue.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <system_error>
#include <unordered_set>

namespace fs = std::filesystem;

namespace ZepraBrowser::HttpCache {

namespace {

bool equalsIgnoreCase(const std::string& a, const char* b) {
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) b++;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
    return s.substr(b, e - b);
}

/// Every value of `name`, joined with ", " (list headers such as Cache-Control and Vary)
std::string joinedHeader(const Headers& headers, const char* name) {
    std::string out;
    for (const auto& [n, v] : headers) {
        if (!equalsIgnoreCase(n, name)) continue;
        if (!out.empty()) out += ", ";
        out += v;
    }
    return out;
}

/// Headers that are not kept with a stored answer (or taken from a 304)
bool excludedHeader(const std::string& name) {
    static const char* const kExcluded[] = {"set-cookie", "set-cookie2", "connection", "keep-alive",
                                            "transfer-encoding", "content-encoding", "content-length",
                                            "proxy-authenticate", "proxy-authorization", "te", "trailer",
                                            "upgrade"};
    for (const char* excluded : kExcluded) {
        if (equalsIgnoreCase(name, excluded)) return true;
    }
    return false;
}

/// The header names a Vary value lists, lowercased
std::vector<std::string> varyNames(const Headers& responseHeaders) {
    std::vector<std::string> names;
    std::string vary = joinedHeader(responseHeaders, "Vary");
    size_t start = 0;
    while (start <= vary.size()) {
        size_t comma = vary.find(',', start);
        if (comma == std::string::npos) comma = vary.size();
        std::string name = lower(trim(vary.substr(start, comma - start)));
        if (!name.empty()) names.push_back(name);
        start = comma + 1;
    }
    return names;
}

/// Days since 1970-01-01 of a civil date (proleptic Gregorian)
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool parseNonNegative(const std::string& digits, int64_t& out) {
    if (digits.empty() || digits.size() > 18) return false;
    int64_t v = 0;
    for (char c : digits) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

uint64_t fnv1a(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

// --- entry files: a magic line, then length-prefixed fields ("<n>:<bytes>\n")

constexpr const char kMagic[] = "ZEPRA-HTTP-CACHE-1\n";

void putField(std::string& out, const std::string& value) {
    out += std::to_string(value.size());
    out += ':';
    out += value;
    out += '\n';
}

void putNumber(std::string& out, int64_t value) { putField(out, std::to_string(value)); }

struct Reader {
    const std::string& data;
    size_t pos = 0;

    bool field(std::string& out) {
        size_t colon = data.find(':', pos);
        if (colon == std::string::npos || colon == pos || colon - pos > 12) return false;
        int64_t len = 0;
        if (!parseNonNegative(data.substr(pos, colon - pos), len)) return false;
        size_t start = colon + 1;
        if ((uint64_t)len > data.size() - start || data.size() - start - (size_t)len < 1) return false;
        if (data[start + (size_t)len] != '\n') return false;
        out.assign(data, start, (size_t)len);
        pos = start + (size_t)len + 1;
        return true;
    }

    bool number(int64_t& out) {
        std::string text;
        if (!field(text)) return false;
        bool negative = !text.empty() && text[0] == '-';
        if (!parseNonNegative(negative ? text.substr(1) : text, out)) return false;
        if (negative) out = -out;
        return true;
    }

    bool headers(Headers& out) {
        int64_t count = 0;
        if (!number(count) || count < 0 || count > 4096) return false;
        for (int64_t i = 0; i < count; i++) {
            std::string name, value;
            if (!field(name) || !field(value)) return false;
            out.emplace_back(std::move(name), std::move(value));
        }
        return true;
    }
};

std::string serialize(const std::string& key, const StoredResponse& r) {
    std::string out(kMagic);
    out.reserve(out.size() + r.body.size() + 1024);
    putField(out, key);
    putField(out, r.finalUrl);
    putNumber(out, r.status);
    putField(out, r.statusText);
    putNumber(out, r.requestTime);
    putNumber(out, r.responseTime);
    putNumber(out, (int64_t)r.headers.size());
    for (const auto& [n, v] : r.headers) {
        putField(out, n);
        putField(out, v);
    }
    putNumber(out, (int64_t)r.varyRequest.size());
    for (const auto& [n, v] : r.varyRequest) {
        putField(out, n);
        putField(out, v);
    }
    putField(out, r.body);
    return out;
}

bool deserialize(const std::string& data, std::string& key, StoredResponse& r) {
    const size_t magicLen = sizeof(kMagic) - 1;
    if (data.size() < magicLen || data.compare(0, magicLen, kMagic) != 0) return false;
    Reader in{data, magicLen};
    int64_t status = 0;
    if (!in.field(key) || !in.field(r.finalUrl) || !in.number(status) || !in.field(r.statusText) ||
        !in.number(r.requestTime) || !in.number(r.responseTime) || !in.headers(r.headers) ||
        !in.headers(r.varyRequest) || !in.field(r.body)) {
        return false;
    }
    if (status < 100 || status > 999) return false;
    r.status = (int)status;
    return in.pos == data.size();
}

size_t entryBytes(const StoredResponse& r) {
    size_t bytes = r.body.size() + r.finalUrl.size() + r.statusText.size() + 128;
    for (const auto& [n, v] : r.headers) bytes += n.size() + v.size() + 16;
    for (const auto& [n, v] : r.varyRequest) bytes += n.size() + v.size() + 16;
    return bytes;
}

// When an entry was last used, for the disk LRU: microseconds since the epoch
int64_t fileTimeMicros(fs::file_time_type t) {
    using namespace std::chrono;
    auto sys = time_point_cast<system_clock::duration>(t - fs::file_time_type::clock::now() + system_clock::now());
    return duration_cast<microseconds>(sys.time_since_epoch()).count();
}

int64_t nowMicros() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace

// ---------------------------------------------------------------------------
// Headers, directives, dates
// ---------------------------------------------------------------------------

std::string headerValue(const Headers& headers, const std::string& name) {
    for (const auto& [n, v] : headers) {
        if (equalsIgnoreCase(n, name.c_str())) return v;
    }
    return "";
}

bool hasHeader(const Headers& headers, const std::string& name) {
    for (const auto& [n, v] : headers) {
        if (equalsIgnoreCase(n, name.c_str())) return true;
    }
    return false;
}

CacheControl parseCacheControl(const std::string& value) {
    CacheControl cc;
    size_t start = 0;
    while (start <= value.size()) {
        // a quoted argument may hold commas
        size_t end = start;
        bool quoted = false;
        while (end < value.size() && (quoted || value[end] != ',')) {
            if (value[end] == '"') quoted = !quoted;
            end++;
        }
        std::string directive = trim(value.substr(start, end - start));
        start = end + 1;
        if (directive.empty()) continue;
        size_t eq = directive.find('=');
        std::string name = lower(trim(directive.substr(0, eq)));
        std::string arg = eq == std::string::npos ? std::string() : trim(directive.substr(eq + 1));
        if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"') arg = arg.substr(1, arg.size() - 2);
        if (name == "no-store") cc.noStore = true;
        else if (name == "no-cache") cc.noCache = true;
        else if (name == "private") cc.isPrivate = true;
        else if (name == "public") cc.isPublic = true;
        else if (name == "must-revalidate") cc.mustRevalidate = true;
        else if (name == "immutable") cc.immutable = true;
        else if (name == "max-age") {
            int64_t seconds = 0;
            // an invalid max-age is stale (RFC 9111 §4.2.1); huge ones are capped
            if (arg.size() > 10) cc.maxAge = 2147483647;
            else cc.maxAge = parseNonNegative(arg, seconds) ? seconds : 0;
        }
    }
    return cc;
}

int64_t parseHttpDate(const std::string& value) {
    static const char* const kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                          "jul", "aug", "sep", "oct", "nov", "dec"};
    std::string text = value;
    for (char& c : text) {
        if (c == ',' || c == '-' || c == '\t') c = ' ';
    }
    int month = -1, hour = -1, minute = -1, second = -1;
    int64_t numbers[2] = {-1, -1};
    int numberCount = 0;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ') i++;
        size_t j = i;
        while (j < text.size() && text[j] != ' ') j++;
        if (j == i) break;
        std::string token = text.substr(i, j - i);
        i = j;
        if (token.find(':') != std::string::npos) {
            unsigned h = 0, m = 0, s = 0;
            char extra = 0;
            if (std::sscanf(token.c_str(), "%2u:%2u:%2u%c", &h, &m, &s, &extra) != 3) return -1;
            hour = (int)h;
            minute = (int)m;
            second = (int)s;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(token[0]))) {
            int64_t n = 0;
            if (!parseNonNegative(token, n) || numberCount >= 2) return -1;
            // the second number is the year; RFC 850 writes it with two digits
            if (numberCount == 1 && token.size() == 2) n += n < 70 ? 2000 : 1900;
            numbers[numberCount++] = n;
            continue;
        }
        if (token.size() >= 3) {
            std::string prefix = lower(token.substr(0, 3));
            for (int m = 0; m < 12; m++) {
                if (prefix == kMonths[m]) month = m;   // no weekday starts like a month
            }
        }
    }
    const int64_t day = numbers[0], year = numbers[1];
    if (month < 0 || hour < 0 || numberCount != 2 || day < 1 || day > 31 || year < 1970 || year > 9999 ||
        hour > 23 || minute > 59 || second > 60) {
        return -1;
    }
    return daysFromCivil(year, (unsigned)month + 1, (unsigned)day) * 86400 + hour * 3600 + minute * 60 + second;
}

// ---------------------------------------------------------------------------
// Freshness (RFC 9111 §4.2)
// ---------------------------------------------------------------------------

int64_t freshnessLifetime(const StoredResponse& r) {
    const CacheControl cc = parseCacheControl(joinedHeader(r.headers, "Cache-Control"));
    if (cc.maxAge >= 0) return cc.maxAge;
    int64_t date = parseHttpDate(headerValue(r.headers, "Date"));
    if (date < 0) date = r.responseTime;
    if (hasHeader(r.headers, "Expires")) {
        // An Expires that does not parse ("0", "-1") means already expired
        int64_t expires = parseHttpDate(headerValue(r.headers, "Expires"));
        return expires < 0 ? 0 : std::max<int64_t>(0, expires - date);
    }
    // Heuristic freshness for answers that say nothing (RFC 9111 §4.2.2)
    static const int kHeuristic[] = {200, 203, 204, 300, 301, 308, 404, 405, 410, 414, 501};
    if (std::find(std::begin(kHeuristic), std::end(kHeuristic), r.status) == std::end(kHeuristic)) return 0;
    int64_t lastModified = parseHttpDate(headerValue(r.headers, "Last-Modified"));
    if (lastModified < 0 || lastModified >= date) return 0;
    return std::min<int64_t>((date - lastModified) / 10, 7 * 86400);
}

int64_t currentAge(const StoredResponse& r, int64_t now) {
    int64_t ageValue = 0;
    parseNonNegative(trim(headerValue(r.headers, "Age")), ageValue);
    int64_t date = parseHttpDate(headerValue(r.headers, "Date"));
    if (date < 0) date = r.responseTime;
    const int64_t apparentAge = std::max<int64_t>(0, r.responseTime - date);
    const int64_t responseDelay = std::max<int64_t>(0, r.responseTime - r.requestTime);
    const int64_t correctedInitialAge = std::max(apparentAge, ageValue + responseDelay);
    const int64_t residentTime = std::max<int64_t>(0, now - r.responseTime);
    return correctedInitialAge + residentTime;
}

bool isFresh(const StoredResponse& r, int64_t now) {
    const std::string cacheControl = joinedHeader(r.headers, "Cache-Control");
    const CacheControl cc = parseCacheControl(cacheControl);
    if (cc.noCache) return false;
    // HTTP/1.0 servers say Pragma: no-cache (only when Cache-Control says nothing)
    if (cacheControl.empty() && lower(headerValue(r.headers, "Pragma")).find("no-cache") != std::string::npos)
        return false;
    return freshnessLifetime(r) > currentAge(r, now);
}

bool isStorable(const std::string& method, const Headers& requestHeaders, int status, const Headers& responseHeaders) {
    if (method != "GET") return false;
    if (hasHeader(requestHeaders, "Range") || hasHeader(responseHeaders, "Content-Range")) return false;
    const CacheControl request = parseCacheControl(joinedHeader(requestHeaders, "Cache-Control"));
    if (request.noStore) return false;
    const CacheControl cc = parseCacheControl(joinedHeader(responseHeaders, "Cache-Control"));
    if (cc.noStore) return false;
    if (hasHeader(requestHeaders, "Authorization") && !cc.isPublic && !cc.mustRevalidate) return false;
    for (const std::string& name : varyNames(responseHeaders)) {
        // the network layer adds these itself, so they cannot be compared here
        if (name == "*" || name == "cookie" || name == "authorization") return false;
    }
    static const int kUnderstood[] = {200, 203, 204, 300, 301, 308, 404, 405, 410, 414, 501};
    if (std::find(std::begin(kUnderstood), std::end(kUnderstood), status) == std::end(kUnderstood)) return false;
    const bool explicitFreshness = cc.maxAge >= 0 || hasHeader(responseHeaders, "Expires");
    const bool validators = hasHeader(responseHeaders, "ETag") || hasHeader(responseHeaders, "Last-Modified");
    // Nothing would ever come of storing it
    if (!explicitFreshness && !validators) return false;
    // Error answers only when they say how long they last
    if (status != 200 && status != 203 && !explicitFreshness) return false;
    return true;
}

std::string cacheKey(const std::string& url) { return url.substr(0, url.find('#')); }

// (a partition is made of sites: neither a line break nor a '#' is in it)
std::string cacheKey(const std::string& partition, const std::string& url) { return partition + '\n' + cacheKey(url); }

int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

Store::Store(Config config) : config_(std::move(config)) {}

// The URL of a key, without the part of the cache
static std::string urlOfKey(const std::string& key) { return key.substr(key.find('\n') + 1); }

// A file is named after its URL and then its whole key: those of one URL in
// all parts of the cache begin the same (invalidateUrl)
static std::string diskNamePrefix(const std::string& url) {
    char name[17];
    std::snprintf(name, sizeof(name), "%016llx", (unsigned long long)fnv1a(url));
    return name;
}

std::string Store::diskPath(const std::string& key) const {
    return config_.diskDir + "/" + diskNamePrefix(urlOfKey(key)) + diskNamePrefix(key) + ".zc";
}

void Store::eraseMemoryLocked(const std::string& key) {
    auto it = memory_.find(key);
    if (it == memory_.end()) return;
    memoryBytes_ -= it->second.bytes;
    lru_.erase(it->second.lru);
    memory_.erase(it);
}

void Store::putMemoryLocked(const std::string& key, std::shared_ptr<const StoredResponse> response) {
    eraseMemoryLocked(key);
    const size_t bytes = entryBytes(*response);
    // One answer may take at most a quarter of the memory cache
    if (bytes > config_.memoryBytes / 4) return;
    while (memoryBytes_ + bytes > config_.memoryBytes && !lru_.empty()) eraseMemoryLocked(lru_.back());
    lru_.push_front(key);
    memory_[key] = {std::move(response), bytes, lru_.begin()};
    memoryBytes_ += bytes;
}

void Store::markOnDiskLocked(const std::string& key, const std::shared_ptr<const StoredResponse>& response) {
    auto it = memory_.find(key);
    // A newer answer may have taken its place meanwhile
    if (it != memory_.end() && it->second.response == response) it->second.onDisk = true;
}

size_t Store::releaseMemoryCopies() {
    std::vector<std::shared_ptr<const StoredResponse>> dropped;   // freed after the lock
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t before = memoryBytes_;
    for (auto it = memory_.begin(); it != memory_.end();) {
        const bool readable = it->second.onDisk && disk_.count(fs::path(diskPath(it->first)).filename().string()) > 0;
        if (!readable) {
            ++it;
            continue;
        }
        memoryBytes_ -= it->second.bytes;
        lru_.erase(it->second.lru);
        dropped.push_back(std::move(it->second.response));
        it = memory_.erase(it);
    }
    return before - memoryBytes_;
}

void Store::ensureDiskIndexLocked() {
    if (diskIndexed_ || config_.diskDir.empty()) return;
    diskIndexed_ = true;
    std::error_code ec;
    fs::create_directories(config_.diskDir, ec);
    if (ec) return;
    for (fs::directory_iterator it(config_.diskDir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        const std::string name = path.filename().string();
        std::error_code fileEc;
        if (name.find(".tmp") != std::string::npos) {
            fs::remove(path, fileEc);   // a write that did not finish
            continue;
        }
        if (path.extension() != ".zc" || !it->is_regular_file(fileEc)) continue;
        if (name.size() != 35) {
            fs::remove(path, fileEc);   // named as before: nothing looks for it any more
            continue;
        }
        const uintmax_t size = it->file_size(fileEc);
        if (fileEc) continue;
        const auto written = it->last_write_time(fileEc);
        disk_[name] = {(size_t)size, fileEc ? 0 : fileTimeMicros(written)};
        diskBytes_ += (size_t)size;
    }
    evictDiskLocked();
}

void Store::evictDiskLocked() {
    while (diskBytes_ > config_.diskBytes && !disk_.empty()) {
        auto oldest = disk_.begin();
        for (auto it = disk_.begin(); it != disk_.end(); ++it) {
            if (it->second.lastUse < oldest->second.lastUse) oldest = it;
        }
        std::error_code ec;
        fs::remove(config_.diskDir + "/" + oldest->first, ec);
        diskBytes_ -= oldest->second.bytes;
        disk_.erase(oldest);
    }
}

void Store::removeDiskLocked(const std::string& key) {
    if (config_.diskDir.empty()) return;
    ensureDiskIndexLocked();
    removeDiskFileLocked(fs::path(diskPath(key)).filename().string());
}

void Store::removeDiskFileLocked(const std::string& name) {
    auto it = disk_.find(name);
    if (it == disk_.end()) return;
    std::error_code ec;
    fs::remove(config_.diskDir + "/" + name, ec);
    diskBytes_ -= it->second.bytes;
    disk_.erase(it);
}

std::shared_ptr<const StoredResponse> Store::readDisk(const std::string& key) {
    std::ifstream file(diskPath(key), std::ios::binary);
    if (!file.is_open()) return nullptr;
    std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    auto response = std::make_shared<StoredResponse>();
    std::string storedKey;
    // another URL with the same file name, or a damaged file
    if (!deserialize(data, storedKey, *response) || storedKey != key) return nullptr;
    return response;
}

bool Store::writeDisk(const std::string& key, const StoredResponse& response) {
    const std::string path = diskPath(key);
    std::string tmp;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tmp = path + ".tmp" + std::to_string(++tempCounter_);
    }
    const std::string data = serialize(key, response);
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) return false;
        file.write(data.data(), (std::streamsize)data.size());
        file.close();   // a full disk may only show here
        if (!file) {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string name = fs::path(path).filename().string();
    auto it = disk_.find(name);
    if (it != disk_.end()) diskBytes_ -= it->second.bytes;
    disk_[name] = {data.size(), nowMicros()};
    diskBytes_ += data.size();
    evictDiskLocked();
    return true;
}

std::shared_ptr<const StoredResponse> Store::findLocked(const std::string& key) {
    auto it = memory_.find(key);
    if (it == memory_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second.lru);
    return it->second.response;
}

Store::Lookup Store::lookup(const std::string& url, const Headers& requestHeaders, int64_t now, bool revalidate) {
    Lookup out;
    const std::string key = cacheKey(url);
    std::shared_ptr<const StoredResponse> found;
    bool onDisk = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        found = findLocked(key);
        if (!found && !config_.diskDir.empty()) {
            ensureDiskIndexLocked();
            onDisk = disk_.count(fs::path(diskPath(key)).filename().string()) > 0;
        }
    }
    if (!found && onDisk) {
        found = readDisk(key);
        std::lock_guard<std::mutex> lock(mutex_);
        if (found) {
            putMemoryLocked(key, found);
            markOnDiskLocked(key, found);
            auto it = disk_.find(fs::path(diskPath(key)).filename().string());
            if (it != disk_.end()) it->second.lastUse = nowMicros();
        } else {
            removeDiskLocked(key);
        }
    }
    if (!found) return out;
    // A response that varies by request headers answers only the same ones
    for (const auto& [name, value] : found->varyRequest) {
        if (trim(headerValue(requestHeaders, name)) != value) return out;
    }
    if (!revalidate && isFresh(*found, now)) {
        out.result = Result::Fresh;
        out.response = *found;
        return out;
    }
    const std::string etag = headerValue(found->headers, "ETag");
    const std::string lastModified = headerValue(found->headers, "Last-Modified");
    if (etag.empty() && lastModified.empty()) return out;
    out.result = Result::Validate;
    out.response = *found;
    if (!etag.empty()) out.conditionalHeaders.emplace_back("If-None-Match", etag);
    if (!lastModified.empty()) out.conditionalHeaders.emplace_back("If-Modified-Since", lastModified);
    return out;
}

void Store::store(const std::string& url, const Headers& requestHeaders, StoredResponse response) {
    const std::string key = cacheKey(url);
    const bool storable = isStorable("GET", requestHeaders, response.status, response.headers) &&
                          response.body.size() <= config_.maxEntryBytes;
    if (!storable) {
        std::lock_guard<std::mutex> lock(mutex_);
        eraseMemoryLocked(key);
        removeDiskLocked(key);
        return;
    }
    Headers kept;
    for (auto& header : response.headers) {
        if (!excludedHeader(header.first)) kept.push_back(std::move(header));
    }
    response.headers = std::move(kept);
    response.varyRequest.clear();
    for (const std::string& name : varyNames(response.headers)) {
        if (name == "accept-encoding") continue;   // bodies are stored decoded
        response.varyRequest.emplace_back(name, trim(headerValue(requestHeaders, name)));
    }
    response.memoryOnly = parseCacheControl(joinedHeader(response.headers, "Cache-Control")).isPrivate;
    auto shared = std::make_shared<const StoredResponse>(std::move(response));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        putMemoryLocked(key, shared);
        if (shared->memoryOnly) removeDiskLocked(key);   // private answers never reach the disk
    }
    if (!shared->memoryOnly && !config_.diskDir.empty()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ensureDiskIndexLocked();
        }
        if (writeDisk(key, *shared)) {
            std::lock_guard<std::mutex> lock(mutex_);
            markOnDiskLocked(key, shared);
        }
    }
}

bool Store::freshen(const std::string& url, const Headers& requestHeaders, const Headers& notModifiedHeaders,
                    int64_t requestTime, int64_t responseTime, StoredResponse& out) {
    Lookup current = lookup(url, requestHeaders, responseTime, true);
    if (current.result == Result::Miss) return false;
    StoredResponse updated = std::move(current.response);
    std::set<std::string> replaced;
    for (const auto& [name, value] : notModifiedHeaders) {
        if (!excludedHeader(name)) replaced.insert(lower(name));
    }
    Headers merged;
    for (auto& header : updated.headers) {
        if (!replaced.count(lower(header.first))) merged.push_back(std::move(header));
    }
    for (const auto& header : notModifiedHeaders) {
        if (!excludedHeader(header.first)) merged.push_back(header);
    }
    updated.headers = std::move(merged);
    updated.requestTime = requestTime;
    updated.responseTime = responseTime;
    out = updated;
    store(url, requestHeaders, std::move(updated));
    return true;
}

void Store::invalidate(const std::string& url) {
    const std::string key = cacheKey(url);
    std::lock_guard<std::mutex> lock(mutex_);
    eraseMemoryLocked(key);
    removeDiskLocked(key);
}

void Store::invalidateUrl(const std::string& url) {
    const std::string wanted = cacheKey(url);
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> gone;
    for (const auto& [key, entry] : memory_) if (urlOfKey(key) == wanted) gone.push_back(key);
    for (const std::string& key : gone) eraseMemoryLocked(key);
    if (config_.diskDir.empty()) return;
    ensureDiskIndexLocked();
    gone.clear();
    const std::string prefix = diskNamePrefix(wanted);
    for (const auto& [name, entry] : disk_) if (name.compare(0, prefix.size(), prefix) == 0) gone.push_back(name);
    for (const std::string& name : gone) removeDiskFileLocked(name);
}

void Store::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    lru_.clear();
    memory_.clear();
    memoryBytes_ = 0;
    if (config_.diskDir.empty()) return;
    ensureDiskIndexLocked();
    for (const auto& [name, entry] : disk_) {
        std::error_code ec;
        fs::remove(config_.diskDir + "/" + name, ec);
    }
    disk_.clear();
    diskBytes_ = 0;
}

size_t Store::memoryBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memoryBytes_;
}

size_t Store::diskBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return diskBytes_;
}

size_t Store::memoryEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return memory_.size();
}

size_t Store::diskEntries() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return disk_.size();
}

// ---------------------------------------------------------------------------
// The browser's cache
// ---------------------------------------------------------------------------

namespace {
std::mutex g_sharedMutex;
Store* g_shared = nullptr;   // never destroyed: network threads may use it at exit
Store::Config g_sharedConfig;

std::mutex g_bypassMutex;
auto& g_bypassTabs = *new std::unordered_set<int>();   // never destroyed, likewise
}  // namespace

void configure(const Store::Config& config) {
    std::lock_guard<std::mutex> lock(g_sharedMutex);
    if (g_shared) return;   // in use already: keep the one requests see
    g_sharedConfig = config;
}

Store& shared() {
    std::lock_guard<std::mutex> lock(g_sharedMutex);
    if (!g_shared) g_shared = new Store(g_sharedConfig);
    return *g_shared;
}

void setTabBypass(int tabId, bool bypass) {
    std::lock_guard<std::mutex> lock(g_bypassMutex);
    if (bypass) g_bypassTabs.insert(tabId);
    else g_bypassTabs.erase(tabId);
}

bool tabBypass(int tabId) {
    std::lock_guard<std::mutex> lock(g_bypassMutex);
    return g_bypassTabs.count(tabId) > 0;
}

}  // namespace ZepraBrowser::HttpCache
