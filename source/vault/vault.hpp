// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Saved passwords, encrypted in one file per account.
//
// A random 256-bit vault key seals everything with AES-256-GCM: sites and
// usernames as well as passwords. The vault key itself is in the file only in
// sealed form, once for each way to open the vault (see UnlockKind). Changing a
// passphrase therefore re-seals one key and no passwords.
//
// What the file shows without a key: that it is a vault, a random ID, which ways
// to open it exist, and its size to the nearest 4 KiB.
//
// What this does not protect from: a program running as the user while the vault
// is open, and an older copy of the file being put back.
//
// Not thread-safe. Opening with a passphrase or PIN takes a fraction of a second
// and 128 MB on purpose: call it off the UI thread. Several processes may use one
// file: every change is made to what is in the file at that moment, under a lock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace ZepraBrowser::Vault {

/// Bytes that are erased from memory when no longer used
class SecretBytes {
public:
    SecretBytes() = default;
    explicit SecretBytes(size_t size) : bytes_(size) {}
    SecretBytes(const uint8_t* data, size_t size) : bytes_(data, data + size) {}
    SecretBytes(const SecretBytes&) = default;
    SecretBytes(SecretBytes&& other) noexcept : bytes_(std::move(other.bytes_)) { other.bytes_.clear(); }
    SecretBytes& operator=(SecretBytes other) noexcept { bytes_.swap(other.bytes_); return *this; }
    ~SecretBytes();

    uint8_t* data() { return bytes_.data(); }
    const uint8_t* data() const { return bytes_.data(); }
    size_t size() const { return bytes_.size(); }
    bool empty() const { return bytes_.empty(); }
    bool operator==(const SecretBytes& other) const;   // takes the same time wherever they differ

private:
    std::vector<uint8_t> bytes_;
};

/// Erases a string's characters, then empties it
void wipe(std::string& text);

enum class Status {
    Ok,
    WrongSecret,    // the passphrase, PIN, recovery key or device key does not open it
    Locked,         // open the vault first
    NotFound,       // no vault file, no such entry, or no such way to open it
    Exists,         // create(): there is a file already
    Damaged,        // not a vault, or changed since we wrote it. Never overwritten
    Unsupported,    // written by a newer version
    WeakSecret,     // too short (see kMinPassphrase, kMinPin)
    InvalidSite,    // not an https origin
    LastUnlock,     // the only way left to open it cannot be removed
    IoError,        // the file could not be read, locked or written; nothing changed
    CryptoFailure,  // OpenSSL failed, for instance no memory or no randomness
};
const char* describe(Status status);

/// The ways to open a vault. A vault has at most one of each.
enum class UnlockKind : uint8_t {
    Passphrase = 1,   // works on any device
    Pin = 2,          // a PIN and this device's key: the file alone is no use for guessing
    Device = 3,       // this device's key alone, so no lock (a Guest account)
    Recovery = 4,     // the key shown once by createRecoveryKey()
};

struct Unlock {
    UnlockKind kind = UnlockKind::Passphrase;
    std::string secret;       // passphrase, PIN or recovery key
    SecretBytes deviceKey;    // for Pin and Device: 32 bytes (device_key_store.hpp)

    static Unlock passphrase(std::string text) { return {UnlockKind::Passphrase, std::move(text), {}}; }
    static Unlock pin(std::string text, SecretBytes key) { return {UnlockKind::Pin, std::move(text), std::move(key)}; }
    static Unlock device(SecretBytes key) { return {UnlockKind::Device, "", std::move(key)}; }
    static Unlock recovery(std::string text) { return {UnlockKind::Recovery, std::move(text), {}}; }

    ~Unlock() { wipe(secret); }
};

inline constexpr size_t kKeySize = 32;
inline constexpr size_t kMinPassphrase = 12;   // bytes; the file alone can be attacked offline
inline constexpr size_t kMinPin = 6;

struct Entry {
    std::string id;          // random, stays the same when the password changes
    std::string site;        // an origin: "https://example.com", "https://example.com:8443"
    std::string username;
    std::string password;
    std::time_t created = 0;
    std::time_t changed = 0;
    std::time_t lastUsed = 0;

    Entry() = default;
    Entry(const Entry&) = default;
    Entry(Entry&& other) noexcept { swap(other); }
    Entry& operator=(Entry other) noexcept { swap(other); return *this; }
    ~Entry() { wipe(password); }
    void swap(Entry& other) noexcept;
};

/// Whether passwords can be saved for a site: exactly an https origin as a URL
/// parser prints it, lower case and without a path. Anything else is refused, not
/// repaired: a wrong guess would hand a password to the wrong site.
bool isSavableSite(const std::string& origin);

/// A random password with lower and upper case letters, digits and, unless
/// refused, symbols. At least 8 long. Empty when there is no randomness.
std::string generatePassword(size_t length = 20, bool symbols = true);

/// Whether a typed recovery key has no typing mistake (it carries a checksum).
/// Case, spaces and dashes do not matter
bool isRecoveryKey(const std::string& text);

class PasswordVault {
public:
    /// `kdfLogN` is the work to try one passphrase or PIN: 2^17 needs 128 MB.
    /// Only tests should lower it (14 to 20)
    explicit PasswordVault(std::string path, uint8_t kdfLogN = 17);
    ~PasswordVault();
    PasswordVault(const PasswordVault&) = delete;
    PasswordVault& operator=(const PasswordVault&) = delete;

    bool exists() const;
    /// The ways to open the file, also while locked; empty when it cannot be read
    std::vector<UnlockKind> unlockKinds() const;

    /// Makes a new, empty vault and leaves it open
    Status create(const Unlock& unlock);
    Status unlock(const Unlock& unlock);
    /// Erases the key and every entry from memory
    void lock();
    bool unlocked() const { return !key_.empty(); }

    /// Adds a way to open the vault, or replaces the one of that kind
    Status setUnlock(const Unlock& unlock);
    Status removeUnlock(UnlockKind kind);
    /// Makes a recovery key, replacing an earlier one. Show it once; it is not kept
    Status createRecoveryKey(std::string& recoveryKey);

    /// Reads what another process may have changed
    Status refresh();
    const std::vector<Entry>& entries() const { return entries_; }
    /// The passwords for exactly this origin, the last used first
    std::vector<Entry> find(const std::string& site) const;

    /// Saves a password, replacing the one for the same site and username
    Status save(const std::string& site, const std::string& username, const std::string& password,
                std::time_t now = std::time(nullptr));
    Status markUsed(const std::string& id, std::time_t now = std::time(nullptr));
    Status remove(const std::string& id);

private:
    struct Contents;
    template <typename Change> Status change(Change&& apply);
    Status readOpen(const SecretBytes& key, Contents& contents) const;

    std::string path_;
    uint8_t kdfLogN_;
    SecretBytes key_;
    std::vector<Entry> entries_;
};

}  // namespace ZepraBrowser::Vault
