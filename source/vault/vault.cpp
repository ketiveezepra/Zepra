// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The file, all numbers little-endian:
//
//   "ZPVAULT" version(1)  vault ID(16)  slot count(1)
//   per slot: kind(1) logN(1) salt(16) nonce(12) sealed vault key(32+16)
//   body nonce(12)  sealed body(...+16)
//
// Each slot is authenticated with the vault ID and its own fields, the body with
// everything before it. So no byte can be changed, and no slot moved between
// vaults, without the vault refusing to open.
#include "vault.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ZepraBrowser::Vault {

// ---------------------------------------------------------------------------
// Secrets in memory
// ---------------------------------------------------------------------------

SecretBytes::~SecretBytes() {
    if (!bytes_.empty()) OPENSSL_cleanse(bytes_.data(), bytes_.size());
}

bool SecretBytes::operator==(const SecretBytes& other) const {
    return size() == other.size() && (empty() || CRYPTO_memcmp(data(), other.data(), size()) == 0);
}

void wipe(std::string& text) {
    if (!text.empty()) OPENSSL_cleanse(text.data(), text.size());
    text.clear();
}

void Entry::swap(Entry& other) noexcept {
    id.swap(other.id);
    site.swap(other.site);
    username.swap(other.username);
    password.swap(other.password);
    std::swap(created, other.created);
    std::swap(changed, other.changed);
    std::swap(lastUsed, other.lastUsed);
}

const char* describe(Status status) {
    switch (status) {
        case Status::Ok:            return "OK";
        case Status::WrongSecret:   return "That does not open the vault";
        case Status::Locked:        return "The vault is locked";
        case Status::NotFound:      return "Not found";
        case Status::Exists:        return "There is a vault already";
        case Status::Damaged:       return "The vault file is damaged";
        case Status::Unsupported:   return "The vault was written by a newer version";
        case Status::WeakSecret:    return "Too short";
        case Status::InvalidSite:   return "Passwords are saved only for secure (https) sites";
        case Status::LastUnlock:    return "This is the only way to open the vault";
        case Status::IoError:       return "The vault file could not be read or written";
        case Status::CryptoFailure: return "Encryption failed";
    }
    return "";
}

namespace {

constexpr char kMagic[] = "ZPVAULT";   // 7 characters, then the version
constexpr uint8_t kVersion = 1;
constexpr size_t kIdSize = 16, kSaltSize = 16, kNonceSize = 12, kTagSize = 16;
constexpr size_t kPrefixSize = 8 + kIdSize;
constexpr size_t kSlotSize = 2 + kSaltSize + kNonceSize + kKeySize + kTagSize;
constexpr size_t kPadding = 4096;
constexpr size_t kMaxFile = 64u << 20;
constexpr uint8_t kMinLogN = 14, kMaxLogN = 20;

using Bytes = std::vector<uint8_t>;

struct Slot {
    UnlockKind kind{};
    uint8_t logN = 0;   // 0 for the kinds that are random keys already
    std::array<uint8_t, kSaltSize> salt{};
    std::array<uint8_t, kNonceSize> nonce{};
    std::array<uint8_t, kKeySize + kTagSize> sealedKey{};
};

struct Header {
    std::array<uint8_t, kIdSize> id{};
    std::vector<Slot> slots;
};

bool usesKdf(UnlockKind kind) { return kind == UnlockKind::Passphrase || kind == UnlockKind::Pin; }

bool randomBytes(uint8_t* out, size_t size) { return RAND_bytes(out, static_cast<int>(size)) == 1; }

struct CipherFree { void operator()(EVP_CIPHER_CTX* c) const { EVP_CIPHER_CTX_free(c); } };
using Cipher = std::unique_ptr<EVP_CIPHER_CTX, CipherFree>;

/// AES-256-GCM; `out` gets the ciphertext, then the tag
bool seal(const SecretBytes& key, const uint8_t* nonce, const Bytes& aad, const uint8_t* in, size_t size, uint8_t* out) {
    Cipher c(EVP_CIPHER_CTX_new());
    int n = 0;
    return c && key.size() == kKeySize && size <= INT_MAX && aad.size() <= INT_MAX &&
           EVP_EncryptInit_ex(c.get(), EVP_aes_256_gcm(), nullptr, key.data(), nonce) == 1 &&
           EVP_EncryptUpdate(c.get(), nullptr, &n, aad.data(), static_cast<int>(aad.size())) == 1 &&
           EVP_EncryptUpdate(c.get(), out, &n, in, static_cast<int>(size)) == 1 &&
           static_cast<size_t>(n) == size &&
           EVP_EncryptFinal_ex(c.get(), out + size, &n) == 1 &&
           EVP_CIPHER_CTX_ctrl(c.get(), EVP_CTRL_GCM_GET_TAG, kTagSize, out + size) == 1;
}

/// The plaintext of `size` bytes (tag included), or nothing when any input differs
std::optional<SecretBytes> open(const SecretBytes& key, const uint8_t* nonce, const Bytes& aad, const uint8_t* in, size_t size) {
    if (key.size() != kKeySize || size <= kTagSize || size > INT_MAX) return std::nullopt;
    size_t length = size - kTagSize;
    SecretBytes out(length);
    std::array<uint8_t, kTagSize> tag;
    std::memcpy(tag.data(), in + length, kTagSize);
    Cipher c(EVP_CIPHER_CTX_new());
    int n = 0;
    if (!c || EVP_DecryptInit_ex(c.get(), EVP_aes_256_gcm(), nullptr, key.data(), nonce) != 1 ||
        EVP_DecryptUpdate(c.get(), nullptr, &n, aad.data(), static_cast<int>(aad.size())) != 1 ||
        EVP_DecryptUpdate(c.get(), out.data(), &n, in, static_cast<int>(length)) != 1 ||
        EVP_CIPHER_CTX_ctrl(c.get(), EVP_CTRL_GCM_SET_TAG, kTagSize, tag.data()) != 1 ||
        EVP_DecryptFinal_ex(c.get(), out.data() + length, &n) != 1) {
        return std::nullopt;
    }
    return out;
}

// ---- recovery keys: 20 random bytes and a 20-bit checksum in base32 -------------

constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";   // Crockford's: no I, L, O, U
constexpr size_t kRecoverySize = 20, kRecoveryChars = 32, kCheckChars = 4;

std::string recoveryChecksum(const uint8_t* key) {
    static constexpr char kLabel[] = "zepra recovery checksum v1";
    Bytes input(kLabel, kLabel + sizeof kLabel);
    input.insert(input.end(), key, key + kRecoverySize);
    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest{};
    SHA256(input.data(), input.size(), digest.data());
    OPENSSL_cleanse(input.data(), input.size());
    uint32_t bits = (uint32_t(digest[0]) << 12) | (uint32_t(digest[1]) << 4) | (digest[2] >> 4);
    std::string out;
    for (int shift = 15; shift >= 0; shift -= 5) out += kAlphabet[(bits >> shift) & 31];
    return out;
}

std::string encodeRecovery(const SecretBytes& key) {
    std::string plain;
    uint32_t bits = 0;
    int have = 0;
    for (size_t i = 0; i < key.size(); ++i) {
        bits = ((bits << 8) | key.data()[i]) & 0xFFFFF;
        for (have += 8; have >= 5; have -= 5) plain += kAlphabet[(bits >> (have - 5)) & 31];
    }
    plain += recoveryChecksum(key.data());
    std::string out;
    for (size_t i = 0; i < plain.size(); ++i) {
        if (i && i % 4 == 0) out += '-';
        out += plain[i];
    }
    wipe(plain);
    return out;
}

std::optional<SecretBytes> decodeRecovery(const std::string& text) {
    std::string plain;
    for (char raw : text) {
        char c = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
        if (c == '-' || std::isspace(static_cast<unsigned char>(c))) continue;
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (!c || !std::strchr(kAlphabet, c)) { wipe(plain); return std::nullopt; }
        plain += c;
    }
    std::optional<SecretBytes> key;
    if (plain.size() == kRecoveryChars + kCheckChars) {
        key.emplace(kRecoverySize);
        uint32_t bits = 0;
        int have = 0;
        size_t at = 0;
        for (size_t i = 0; i < kRecoveryChars; ++i) {
            bits = ((bits << 5) | static_cast<uint32_t>(std::strchr(kAlphabet, plain[i]) - kAlphabet)) & 0xFFFFF;
            if ((have += 5) >= 8) {
                have -= 8;
                key->data()[at++] = static_cast<uint8_t>(bits >> have);
            }
        }
        if (plain.compare(kRecoveryChars, kCheckChars, recoveryChecksum(key->data())) != 0) key.reset();
    }
    wipe(plain);
    return key;
}

// ---- the key that seals the vault key in a slot ----------------------------------

std::optional<SecretBytes> hmac(const SecretBytes& key, const char* label, const uint8_t* data, size_t size) {
    SecretBytes input(std::strlen(label) + 1 + size);   // the label's end keeps labels apart
    std::memcpy(input.data(), label, std::strlen(label) + 1);
    std::memcpy(input.data() + std::strlen(label) + 1, data, size);
    SecretBytes out(kKeySize);
    unsigned length = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), input.data(), input.size(), out.data(), &length) ||
        length != kKeySize) return std::nullopt;
    return out;
}

Status slotKey(const Unlock& unlock, const Slot& slot, SecretBytes& out) {
    bool needsDevice = unlock.kind == UnlockKind::Pin || unlock.kind == UnlockKind::Device;
    if (needsDevice && unlock.deviceKey.size() != kKeySize) return Status::WrongSecret;

    std::optional<SecretBytes> key;
    if (usesKdf(unlock.kind)) {
        SecretBytes stretched(kKeySize);
        uint64_t n = uint64_t(1) << slot.logN;
        if (EVP_PBE_scrypt(unlock.secret.data(), unlock.secret.size(), slot.salt.data(), slot.salt.size(),
                           n, 8, 1, n * 1024 + (32u << 20), stretched.data(), stretched.size()) != 1) {
            return Status::CryptoFailure;
        }
        key = unlock.kind == UnlockKind::Passphrase
                  ? std::optional<SecretBytes>(std::move(stretched))
                  : hmac(unlock.deviceKey, "zepra vault pin v1", stretched.data(), stretched.size());
    } else if (unlock.kind == UnlockKind::Device) {
        key = hmac(unlock.deviceKey, "zepra vault device v1", slot.salt.data(), slot.salt.size());
    } else {
        std::optional<SecretBytes> recovery = decodeRecovery(unlock.secret);
        if (!recovery) return Status::WrongSecret;
        key = hmac(*recovery, "zepra vault recovery v1", slot.salt.data(), slot.salt.size());
    }
    if (!key) return Status::CryptoFailure;
    out = std::move(*key);
    return Status::Ok;
}

Bytes prefix(const Header& header) {
    Bytes out(kMagic, kMagic + 7);
    out.push_back(kVersion);
    out.insert(out.end(), header.id.begin(), header.id.end());
    return out;
}

Bytes slotAad(const Header& header, const Slot& slot) {
    Bytes out = prefix(header);
    out.push_back(static_cast<uint8_t>(slot.kind));
    out.push_back(slot.logN);
    out.insert(out.end(), slot.salt.begin(), slot.salt.end());
    return out;
}

Bytes encodeHeader(const Header& header) {
    Bytes out = prefix(header);
    out.push_back(static_cast<uint8_t>(header.slots.size()));
    for (const Slot& s : header.slots) {
        out.push_back(static_cast<uint8_t>(s.kind));
        out.push_back(s.logN);
        out.insert(out.end(), s.salt.begin(), s.salt.end());
        out.insert(out.end(), s.nonce.begin(), s.nonce.end());
        out.insert(out.end(), s.sealedKey.begin(), s.sealedKey.end());
    }
    return out;
}

/// Checks the shape only; `size` receives the header's length
Status decodeHeader(const Bytes& file, Header& header, size_t& size) {
    if (file.size() < kPrefixSize + 1 || std::memcmp(file.data(), kMagic, 7) != 0) return Status::Damaged;
    if (file[7] != kVersion) return file[7] > kVersion ? Status::Unsupported : Status::Damaged;
    std::copy_n(file.data() + 8, kIdSize, header.id.begin());
    size_t count = file[kPrefixSize];
    size = kPrefixSize + 1 + count * kSlotSize;
    if (count < 1 || count > 4 || file.size() < size + kNonceSize + kTagSize + 1) return Status::Damaged;
    const uint8_t* p = file.data() + kPrefixSize + 1;
    header.slots.clear();
    for (size_t i = 0; i < count; ++i) {
        Slot s;
        if (*p < 1 || *p > 4) return Status::Damaged;
        s.kind = static_cast<UnlockKind>(*p++);
        s.logN = *p++;
        // Bounded, so a changed file cannot ask for terabytes of memory
        if (usesKdf(s.kind) ? (s.logN < kMinLogN || s.logN > kMaxLogN) : s.logN != 0) return Status::Damaged;
        for (const Slot& other : header.slots) if (other.kind == s.kind) return Status::Damaged;
        std::copy_n(p, s.salt.size(), s.salt.begin());           p += s.salt.size();
        std::copy_n(p, s.nonce.size(), s.nonce.begin());         p += s.nonce.size();
        std::copy_n(p, s.sealedKey.size(), s.sealedKey.begin()); p += s.sealedKey.size();
        header.slots.push_back(s);
    }
    return Status::Ok;
}

Status checkStrength(const Unlock& unlock) {
    if (unlock.kind == UnlockKind::Passphrase && unlock.secret.size() < kMinPassphrase) return Status::WeakSecret;
    if (unlock.kind == UnlockKind::Pin && unlock.secret.size() < kMinPin) return Status::WeakSecret;
    return Status::Ok;
}

/// Seals the vault key for one way to open it, replacing the slot of that kind
Status putSlot(Header& header, const Unlock& unlock, const SecretBytes& vaultKey, uint8_t logN) {
    if (Status s = checkStrength(unlock); s != Status::Ok) return s;
    Slot slot;
    slot.kind = unlock.kind;
    slot.logN = usesKdf(unlock.kind) ? logN : 0;
    if (!randomBytes(slot.salt.data(), slot.salt.size()) || !randomBytes(slot.nonce.data(), slot.nonce.size())) {
        return Status::CryptoFailure;
    }
    SecretBytes key;
    if (Status s = slotKey(unlock, slot, key); s != Status::Ok) return s;
    if (!seal(key, slot.nonce.data(), slotAad(header, slot), vaultKey.data(), vaultKey.size(), slot.sealedKey.data())) {
        return Status::CryptoFailure;
    }
    for (Slot& old : header.slots) {
        if (old.kind == slot.kind) { old = slot; return Status::Ok; }
    }
    header.slots.push_back(slot);
    return Status::Ok;
}

// ---- the entries -------------------------------------------------------------------

/// Appends to memory reserved in one go, so no copy of a password is left behind
class Writer {
public:
    explicit Writer(SecretBytes& out) : out_(out) {}
    void number(uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out_.data()[at_++] = static_cast<uint8_t>(v >> (8 * i));
    }
    void text(const std::string& s) {
        number(s.size(), 4);
        std::memcpy(out_.data() + at_, s.data(), s.size());
        at_ += s.size();
    }

private:
    SecretBytes& out_;
    size_t at_ = 0;
};

class Reader {
public:
    explicit Reader(const SecretBytes& in) : in_(in) {}
    uint64_t number(int bytes) {
        if (!has(static_cast<size_t>(bytes))) return 0;
        uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= uint64_t(in_.data()[at_++]) << (8 * i);
        return v;
    }
    std::string text() {
        size_t size = static_cast<size_t>(number(4));
        if (!has(size)) return "";
        std::string s(reinterpret_cast<const char*>(in_.data()) + at_, size);
        at_ += size;
        return s;
    }
    bool ok() const { return ok_; }

private:
    bool has(size_t size) { return ok_ = ok_ && size <= in_.size() - at_; }
    const SecretBytes& in_;
    size_t at_ = 0;
    bool ok_ = true;
};

SecretBytes encodeEntries(const std::vector<Entry>& entries) {
    size_t size = 4;
    for (const Entry& e : entries) {
        size += 4 * 4 + 3 * 8 + e.id.size() + e.site.size() + e.username.size() + e.password.size();
    }
    SecretBytes out((size + kPadding - 1) / kPadding * kPadding);   // the rest stays zero
    Writer w(out);
    w.number(entries.size(), 4);
    for (const Entry& e : entries) {
        w.text(e.id);
        w.text(e.site);
        w.text(e.username);
        w.text(e.password);
        for (std::time_t t : {e.created, e.changed, e.lastUsed}) w.number(static_cast<uint64_t>(t), 8);
    }
    return out;
}

bool decodeEntries(const SecretBytes& in, std::vector<Entry>& entries) {
    Reader r(in);
    uint64_t count = r.number(4);
    entries.clear();
    for (uint64_t i = 0; i < count && r.ok(); ++i) {
        Entry e;
        e.id = r.text();
        e.site = r.text();
        e.username = r.text();
        e.password = r.text();
        for (std::time_t* t : {&e.created, &e.changed, &e.lastUsed}) *t = static_cast<std::time_t>(r.number(8));
        entries.push_back(std::move(e));
    }
    return r.ok();
}

// ---- the file ------------------------------------------------------------------------

fs::path toPath(const std::string& utf8) {
    return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

#ifdef _WIN32

/// Held while a change is read, made and written, so that two browsers cannot lose
/// each other's passwords. The lock is on a file beside the vault: the vault's own
/// file is replaced by every write.
class FileLock {
public:
    explicit FileLock(const std::string& path) {
        fs::path file = toPath(path + ".lock");
        for (int i = 0; i < 100 && handle_ == INVALID_HANDLE_VALUE; ++i) {
            if (i) std::this_thread::sleep_for(std::chrono::milliseconds(30));
            handle_ = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
    }
    ~FileLock() { if (held()) CloseHandle(handle_); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    bool held() const { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

Status readFile(const std::string& path, Bytes& out) {
    HANDLE f = CreateFileW(toPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Status::NotFound : Status::IoError;
    }
    LARGE_INTEGER size{};
    Status status = GetFileSizeEx(f, &size) ? Status::Ok : Status::IoError;
    if (status == Status::Ok && size.QuadPart > static_cast<LONGLONG>(kMaxFile)) status = Status::Damaged;
    if (status == Status::Ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) || got != out.size()) status = Status::IoError;
    }
    CloseHandle(f);
    return status;
}

bool writeFile(const std::string& path, const Bytes& data) {
    fs::path target = toPath(path), temp = toPath(path + ".tmp");
    HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &put, nullptr) && put == data.size() &&
              FlushFileBuffers(f);
    CloseHandle(f);
    ok = ok && MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(temp.c_str());
    return ok;
}

#else

class FileLock {
public:
    explicit FileLock(const std::string& path) {
        int fd = ::open((path + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        for (int i = 0; fd >= 0 && i < 100; ++i) {
            if (i) std::this_thread::sleep_for(std::chrono::milliseconds(30));
            if (::flock(fd, LOCK_EX | LOCK_NB) == 0) { fd_ = fd; return; }
            if (errno != EWOULDBLOCK && errno != EINTR) break;
        }
        if (fd >= 0) ::close(fd);
    }
    ~FileLock() { if (held()) ::close(fd_); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    bool held() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

Status readFile(const std::string& path, Bytes& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? Status::NotFound : Status::IoError;
    struct stat info{};
    Status status = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) ? Status::Ok : Status::IoError;
    if (status == Status::Ok && info.st_size > static_cast<off_t>(kMaxFile)) status = Status::Damaged;
    if (status == Status::Ok) {
        out.resize(static_cast<size_t>(info.st_size));
        size_t at = 0;
        while (at < out.size()) {
            ssize_t n = ::read(fd, out.data() + at, out.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { status = Status::IoError; break; }
            at += static_cast<size_t>(n);
        }
    }
    ::close(fd);
    return status;
}

/// Through a temporary file and a rename: after a crash or a full disk there is the
/// old vault or the new one, never half of one
bool writeFile(const std::string& path, const Bytes& data) {
    std::string temp = path + ".tmp";
    ::unlink(temp.c_str());   // left by a crash; O_EXCL then also refuses a planted link
    int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t at = 0;
    bool ok = true;
    while (ok && at < data.size()) {
        ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false; else at += static_cast<size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::rename(temp.c_str(), path.c_str()) == 0;
    if (!ok) { ::unlink(temp.c_str()); return false; }
    std::string folder = fs::path(path).parent_path().string();
    int dir = ::open(folder.empty() ? "." : folder.c_str(), O_RDONLY | O_CLOEXEC);
    if (dir >= 0) { ::fsync(dir); ::close(dir); }   // keeps the rename through a power cut
    return true;
}

#endif

Status writeVault(const std::string& path, const Header& header, const std::vector<Entry>& entries, const SecretBytes& key) {
    Bytes file = encodeHeader(header);
    Bytes aad = file;
    std::array<uint8_t, kNonceSize> nonce;
    if (!randomBytes(nonce.data(), nonce.size())) return Status::CryptoFailure;
    file.insert(file.end(), nonce.begin(), nonce.end());
    SecretBytes body = encodeEntries(entries);
    size_t at = file.size();
    if (at + body.size() + kTagSize > kMaxFile) return Status::IoError;
    file.resize(at + body.size() + kTagSize);
    if (!seal(key, nonce.data(), aad, body.data(), body.size(), file.data() + at)) return Status::CryptoFailure;
    return writeFile(path, file) ? Status::Ok : Status::IoError;
}

Status openBody(const Bytes& file, size_t headerSize, const SecretBytes& key, std::vector<Entry>& entries) {
    Bytes aad(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(headerSize));
    const uint8_t* nonce = file.data() + headerSize;
    auto body = open(key, nonce, aad, nonce + kNonceSize, file.size() - headerSize - kNonceSize);
    return body && decodeEntries(*body, entries) ? Status::Ok : Status::Damaged;
}

std::string randomId() {
    std::array<uint8_t, 16> bytes;
    if (!randomBytes(bytes.data(), bytes.size())) return "";
    std::string out;
    for (uint8_t b : bytes) { out += "0123456789abcdef"[b >> 4]; out += "0123456789abcdef"[b & 15]; }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// Sites, generated passwords, recovery keys
// ---------------------------------------------------------------------------

bool isSavableSite(const std::string& origin) {
    static constexpr char kScheme[] = "https://";
    if (origin.compare(0, 8, kScheme) != 0) return false;
    size_t at = 8;
    auto lowerAlnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (at < origin.size() && origin[at] == '[') {   // an IPv6 address
        size_t end = origin.find(']', at);
        if (end == std::string::npos || end < at + 3) return false;
        for (size_t i = at + 1; i < end; ++i) {
            char c = origin[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == ':' || c == '.')) return false;
        }
        at = end + 1;
    } else {
        size_t start = at;
        for (; at < origin.size() && origin[at] != ':'; ++at) {
            char c = origin[at];
            if (!lowerAlnum(c) && c != '-' && c != '.' && c != '_') return false;
            if (c == '.' && (at == start || origin[at - 1] == '.')) return false;
        }
        if (at == start || at - start > 253) return false;
    }
    if (at == origin.size()) return true;
    if (origin[at++] != ':') return false;
    if (at == origin.size() || origin.size() - at > 5 || origin[at] == '0') return false;
    int port = 0;
    for (; at < origin.size(); ++at) {
        if (origin[at] < '0' || origin[at] > '9') return false;
        port = port * 10 + (origin[at] - '0');
    }
    return port <= 65535 && port != 443;   // a parser leaves the default port out
}

std::string generatePassword(size_t length, bool symbols) {
    const std::string sets[] = {"abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ", "0123456789",
                                "!#$%&*+-=?@^_~"};
    const size_t used = symbols ? 4 : 3;
    std::string all;
    for (size_t i = 0; i < used; ++i) all += sets[i];
    length = std::max<size_t>(length, 8);
    const unsigned fair = 256 - 256 % static_cast<unsigned>(all.size());   // above it, some would be likelier
    for (;;) {
        std::string out;
        while (out.size() < length) {
            uint8_t b = 0;
            if (!randomBytes(&b, 1)) { wipe(out); return ""; }
            if (b < fair) out += all[b % all.size()];
        }
        // Drawn again until every kind is there: placing one of each would be guessable
        bool complete = true;
        for (size_t i = 0; i < used; ++i) complete = complete && out.find_first_of(sets[i]) != std::string::npos;
        if (complete) return out;
        wipe(out);
    }
}

bool isRecoveryKey(const std::string& text) { return decodeRecovery(text).has_value(); }

// ---------------------------------------------------------------------------
// PasswordVault
// ---------------------------------------------------------------------------

struct PasswordVault::Contents {
    Header header;
    std::vector<Entry> entries;
};

PasswordVault::PasswordVault(std::string path, uint8_t kdfLogN)
    : path_(std::move(path)), kdfLogN_(std::clamp(kdfLogN, kMinLogN, kMaxLogN)) {}

PasswordVault::~PasswordVault() = default;

bool PasswordVault::exists() const {
    std::error_code ec;
    return fs::exists(toPath(path_), ec);
}

std::vector<UnlockKind> PasswordVault::unlockKinds() const {
    Bytes file;
    Header header;
    size_t size = 0;
    std::vector<UnlockKind> out;
    if (readFile(path_, file) == Status::Ok && decodeHeader(file, header, size) == Status::Ok) {
        for (const Slot& s : header.slots) out.push_back(s.kind);
    }
    return out;
}

Status PasswordVault::create(const Unlock& unlock) {
    if (Status s = checkStrength(unlock); s != Status::Ok) return s;
    std::error_code ec;
    fs::path folder = toPath(path_).parent_path();
    if (!folder.empty()) fs::create_directories(folder, ec);
    FileLock held(path_);
    if (!held.held()) return Status::IoError;
    if (exists()) return Status::Exists;

    Header header;
    SecretBytes key(kKeySize);
    if (!randomBytes(header.id.data(), header.id.size()) || !randomBytes(key.data(), key.size())) return Status::CryptoFailure;
    if (Status s = putSlot(header, unlock, key, kdfLogN_); s != Status::Ok) return s;
    if (Status s = writeVault(path_, header, {}, key); s != Status::Ok) return s;
    entries_.clear();
    key_ = std::move(key);
    return Status::Ok;
}

Status PasswordVault::unlock(const Unlock& unlock) {
    Bytes file;
    if (Status s = readFile(path_, file); s != Status::Ok) return s;
    Header header;
    size_t size = 0;
    if (Status s = decodeHeader(file, header, size); s != Status::Ok) return s;
    auto slot = std::find_if(header.slots.begin(), header.slots.end(), [&](const Slot& s) { return s.kind == unlock.kind; });
    if (slot == header.slots.end()) return Status::NotFound;

    SecretBytes wrap;
    if (Status s = slotKey(unlock, *slot, wrap); s != Status::Ok) return s;
    auto key = open(wrap, slot->nonce.data(), slotAad(header, *slot), slot->sealedKey.data(), slot->sealedKey.size());
    if (!key) return Status::WrongSecret;
    std::vector<Entry> entries;
    if (Status s = openBody(file, size, *key, entries); s != Status::Ok) return s;
    key_ = std::move(*key);
    entries_ = std::move(entries);
    return Status::Ok;
}

void PasswordVault::lock() {
    key_ = SecretBytes();
    entries_.clear();
    entries_.shrink_to_fit();
}

Status PasswordVault::readOpen(const SecretBytes& key, Contents& contents) const {
    Bytes file;
    if (Status s = readFile(path_, file); s != Status::Ok) return s;
    size_t size = 0;
    if (Status s = decodeHeader(file, contents.header, size); s != Status::Ok) return s;
    return openBody(file, size, key, contents.entries);
}

/// Applies a change to what the file holds now, and keeps it only when it is written
template <typename Change>
Status PasswordVault::change(Change&& apply) {
    if (!unlocked()) return Status::Locked;
    FileLock held(path_);
    if (!held.held()) return Status::IoError;
    Contents contents;
    if (Status s = readOpen(key_, contents); s != Status::Ok) return s;
    if (Status s = apply(contents); s != Status::Ok) return s;
    if (Status s = writeVault(path_, contents.header, contents.entries, key_); s != Status::Ok) return s;
    entries_ = std::move(contents.entries);
    return Status::Ok;
}

Status PasswordVault::refresh() {
    if (!unlocked()) return Status::Locked;
    Contents contents;
    if (Status s = readOpen(key_, contents); s != Status::Ok) return s;
    entries_ = std::move(contents.entries);
    return Status::Ok;
}

Status PasswordVault::setUnlock(const Unlock& unlock) {
    return change([&](Contents& c) { return putSlot(c.header, unlock, key_, kdfLogN_); });
}

Status PasswordVault::removeUnlock(UnlockKind kind) {
    return change([&](Contents& c) {
        auto& slots = c.header.slots;
        auto slot = std::find_if(slots.begin(), slots.end(), [&](const Slot& s) { return s.kind == kind; });
        if (slot == slots.end()) return Status::NotFound;
        if (slots.size() == 1) return Status::LastUnlock;
        slots.erase(slot);
        return Status::Ok;
    });
}

Status PasswordVault::createRecoveryKey(std::string& recoveryKey) {
    if (!unlocked()) return Status::Locked;
    SecretBytes bytes(kRecoverySize);
    if (!randomBytes(bytes.data(), bytes.size())) return Status::CryptoFailure;
    Unlock unlock = Unlock::recovery(encodeRecovery(bytes));
    Status status = setUnlock(unlock);
    if (status == Status::Ok) recoveryKey = unlock.secret;
    wipe(unlock.secret);
    return status;
}

std::vector<Entry> PasswordVault::find(const std::string& site) const {
    std::vector<Entry> out;
    for (const Entry& e : entries_) if (e.site == site) out.push_back(e);
    std::stable_sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.lastUsed > b.lastUsed; });
    return out;
}

Status PasswordVault::save(const std::string& site, const std::string& username, const std::string& password,
                           std::time_t now) {
    if (!unlocked()) return Status::Locked;
    if (!isSavableSite(site)) return Status::InvalidSite;
    return change([&](Contents& c) {
        for (Entry& e : c.entries) {
            if (e.site != site || e.username != username) continue;
            if (e.password != password) {
                wipe(e.password);
                e.password = password;
                e.changed = now;
            }
            e.lastUsed = now;
            return Status::Ok;
        }
        Entry e;
        e.id = randomId();
        if (e.id.empty()) return Status::CryptoFailure;
        e.site = site;
        e.username = username;
        e.password = password;
        e.created = e.changed = e.lastUsed = now;
        c.entries.push_back(std::move(e));
        return Status::Ok;
    });
}

Status PasswordVault::markUsed(const std::string& id, std::time_t now) {
    return change([&](Contents& c) {
        for (Entry& e : c.entries) if (e.id == id) { e.lastUsed = now; return Status::Ok; }
        return Status::NotFound;
    });
}

Status PasswordVault::remove(const std::string& id) {
    return change([&](Contents& c) {
        auto e = std::find_if(c.entries.begin(), c.entries.end(), [&](const Entry& x) { return x.id == id; });
        if (e == c.entries.end()) return Status::NotFound;
        c.entries.erase(e);
        return Status::Ok;
    });
}

}  // namespace ZepraBrowser::Vault
