// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "local_accounts.hpp"

#include "user_data.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <tuple>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace UD = ZepraBrowser::UserData;

namespace ZepraBrowser::Accounts {

using Vault::PasswordVault;
using Vault::SecretBytes;
using Vault::Status;
using Vault::Unlock;
using Vault::UnlockKind;

namespace {

// Written last when an account is made: a folder without it is not an account
constexpr const char* kInfoFile = "/account-info.tsv";
constexpr const char* kEraseFile = "/erase-requested";

bool isAccountId(const std::string& id) {
    return id.size() == 16 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

std::string newId() {
    std::random_device random;   // tells accounts apart; it is no secret
    char text[17];
    std::snprintf(text, sizeof text, "%08x%08x", static_cast<unsigned>(random()), static_cast<unsigned>(random()));
    return text;
}

std::string keyName(const std::string& id) { return "vault-" + id; }

bool has(const std::vector<UnlockKind>& kinds, UnlockKind kind) {
    return std::find(kinds.begin(), kinds.end(), kind) != kinds.end();
}

}  // namespace

std::string cleanName(const std::string& name) {
    std::string out = UD::cleanTitle(name);
    size_t characters = 0;
    for (size_t i = 0; i < out.size(); ++i) {
        if ((static_cast<unsigned char>(out[i]) & 0xC0) != 0x80 && ++characters > 40) {
            out.resize(i);
            break;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string accountArgument(int argc, char** argv) {
    static const std::string option = "--account=";
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]).rfind(option, 0) == 0) return argv[i] + option.size();
    }
    return "";
}

const char* pageArgument(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] != '-') return argv[i];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// InUse
// ---------------------------------------------------------------------------

#ifdef _WIN32

InUse::InUse(const std::string& folder, bool alone) {
    HANDLE file = CreateFileW(fs::path(folder + "/in-use.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    OVERLAPPED at{};
    if (LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | (alone ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, 1, 0, &at)) handle_ = file;
    else CloseHandle(file);
}
InUse::~InUse() { if (handle_) CloseHandle(static_cast<HANDLE>(handle_)); }

#else

// The descriptor plus one, so that null means none
InUse::InUse(const std::string& folder, bool alone) {
    int fd = ::open((folder + "/in-use.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return;
    if (::flock(fd, (alone ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0) handle_ = reinterpret_cast<void*>(static_cast<intptr_t>(fd) + 1);
    else ::close(fd);
}
InUse::~InUse() { if (handle_) ::close(static_cast<int>(reinterpret_cast<intptr_t>(handle_) - 1)); }

#endif

InUse::InUse(InUse&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
InUse& InUse::operator=(InUse&& other) noexcept {
    std::swap(handle_, other.handle_);
    return *this;
}
bool InUse::held() const { return handle_ != nullptr; }

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

Store::Store(std::string baseFolder, KeyStoreOpener systemKeys, uint8_t kdfLogN)
    : base_(std::move(baseFolder)), systemKeys_(std::move(systemKeys)), kdfLogN_(kdfLogN) {}

std::string Store::folder(const std::string& id) const { return id == kMainId ? base_ : base_ + "/accounts/" + id; }

std::optional<Info> Store::read(const std::string& id) const {
    if (id == kMainId) return Info{kMainId, Kind::Main, "Main account"};
    if (!isAccountId(id)) return std::nullopt;
    std::ifstream in(folder(id) + kInfoFile, std::ios::binary);
    std::string line;
    if (!std::getline(in, line)) return std::nullopt;
    auto fields = UD::splitFields(line);
    if (fields.size() < 2) return std::nullopt;
    if (fields[0] == "guest") return Info{id, Kind::Guest, "Guest"};
    if (fields[0] != "local") return std::nullopt;   // a newer version's
    std::string name = cleanName(fields[1]);
    return Info{id, Kind::Local, name.empty() ? "Local account" : name};
}

std::optional<Info> Store::find(const std::string& id) const {
    std::error_code ec;
    if (id != kMainId && isAccountId(id) && fs::exists(folder(id) + kEraseFile, ec)) return std::nullopt;
    return read(id);
}

std::vector<Info> Store::all() const {
    std::vector<Info> out;
    std::error_code ec;
    for (fs::directory_iterator it(base_ + "/accounts", ec), end; !ec && it != end; it.increment(ec)) {
        if (auto info = find(it->path().filename().string())) out.push_back(*info);
    }
    std::sort(out.begin(), out.end(), [](const Info& a, const Info& b) {
        return std::tie(a.kind, a.name, a.id) < std::tie(b.kind, b.name, b.id);
    });
    out.insert(out.begin(), *read(kMainId));
    return out;
}

std::string Store::lastUsed() const {
    std::ifstream in(base_ + "/last-account");
    std::string id;
    std::getline(in, id);
    return find(id) ? id : kMainId;
}

void Store::setLastUsed(const std::string& id) {
    if (lastUsed() != id) UD::writeFileAtomic(base_ + "/last-account", id + "\n");
}

bool Store::canUsePin() const {
    auto keys = systemKeys_();
    return keys && keys->secure();
}

Status Store::makeFolder(const std::string& id) const {
    std::error_code ec;
    fs::create_directories(base_ + "/accounts", ec);
    if (!fs::create_directory(folder(id), ec) || ec) return Status::IoError;
    // The user's alone, whatever the umask says
    for (const std::string& path : {base_ + "/accounts", folder(id)}) {
        fs::permissions(path, fs::perms::owner_all, ec);
        if (ec) return Status::IoError;
    }
    return Status::Ok;
}

bool Store::finishFolder(const Info& info) const {
    return UD::writeFileAtomic(folder(info.id) + kInfoFile,
                               std::string(info.kind == Kind::Guest ? "guest" : "local") + "\t" +
                                   UD::escapeField(info.name) + "\n");
}

Status Store::pinKey(const std::string& id, bool make, SecretBytes& key) const {
    auto keys = systemKeys_();
    if (!keys || !keys->secure()) return Status::IoError;
    return make ? keys->loadOrCreate(keyName(id), key) : keys->load(keyName(id), key);
}

Status Store::createLocal(const std::string& name, UnlockKind kind, const std::string& secret, Info& made,
                          std::string& recoveryKey) {
    // Refused before anything is made
    if (kind == UnlockKind::Pin ? secret.size() < Vault::kMinPin : secret.size() < Vault::kMinPassphrase) {
        return Status::WeakSecret;
    }
    Info info{newId(), Kind::Local, cleanName(name)};
    if (info.name.empty()) info.name = "Local account";
    if (Status s = makeFolder(info.id); s != Status::Ok) return s;

    std::string key;
    Status status = Status::Ok;
    {
        PasswordVault vault(vaultPath(info.id), kdfLogN_);
        SecretBytes deviceKey;
        if (kind == UnlockKind::Pin) status = pinKey(info.id, true, deviceKey);
        if (status == Status::Ok) {
            status = vault.create(kind == UnlockKind::Pin ? Unlock::pin(secret, deviceKey) : Unlock::passphrase(secret));
        }
        if (status == Status::Ok) status = vault.createRecoveryKey(key);
    }
    if (status == Status::Ok && !finishFolder(info)) status = Status::IoError;
    if (status != Status::Ok) {
        if (kind == UnlockKind::Pin) {
            if (auto keys = systemKeys_()) keys->erase(keyName(info.id));   // it may have been made before the vault failed
        }
        erase(info.id);
        Vault::wipe(key);
        return status;
    }
    made = info;
    recoveryKey = std::move(key);
    return Status::Ok;
}

Status Store::guest(Info& made) {
    for (const Info& info : all()) {
        if (info.kind == Kind::Guest) { made = info; return Status::Ok; }
    }
    Info info{newId(), Kind::Guest, "Guest"};
    if (Status s = makeFolder(info.id); s != Status::Ok) return s;
    if (!finishFolder(info)) { erase(info.id); return Status::IoError; }
    made = info;
    return Status::Ok;
}

bool Store::inUse(const std::string& id) const {
    std::error_code ec;
    return fs::is_directory(folder(id), ec) && !InUse(folder(id), true).held();
}

bool Store::erase(const std::string& id) {
    if (!isAccountId(id)) return false;   // never Main, never a path
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(folder(id), ec))) return false;
    {
        InUse alone(folder(id), true);
        if (!alone.held()) return false;
        // From here it is no account any more, also when deleting stops halfway
        if (!UD::writeFileAtomic(folder(id) + kEraseFile, "\n")) return false;
#ifdef _WIN32
        alone = InUse();   // an open file cannot be deleted there
#endif
        // The key first: without it what is left of a PIN's or Guest's vault opens no more.
        // A key store that does not answer leaves a key that opens nothing
        if (fs::exists(vaultPath(id), ec)) {
            if (auto keys = systemKeys_()) keys->erase(keyName(id));
        }
        fs::remove_all(folder(id), ec);
    }
    return !fs::exists(folder(id), ec);
}

bool Store::requestErase(const std::string& id) {
    return isAccountId(id) && UD::writeFileAtomic(folder(id) + kEraseFile, "\n");
}

void Store::eraseRequested() {
    std::vector<std::string> ids;
    std::error_code ec;
    for (fs::directory_iterator it(base_ + "/accounts", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code missing;
        if (fs::exists(it->path().string() + kEraseFile, missing)) ids.push_back(it->path().filename().string());
    }
    for (const std::string& id : ids) erase(id);
}

Status Store::unlock(const std::string& id, const std::string& typed, PasswordVault& vault) const {
    const auto kinds = vault.unlockKinds();
    if (kinds.empty()) {   // missing, damaged or newer: unlock() says which
        return vault.unlock(Unlock::passphrase(typed));
    }
    if (Vault::isRecoveryKey(typed) && has(kinds, UnlockKind::Recovery)) {
        if (Status s = vault.unlock(Unlock::recovery(typed)); s != Status::WrongSecret) return s;
    }
    if (has(kinds, UnlockKind::Passphrase)) {
        if (Status s = vault.unlock(Unlock::passphrase(typed)); s != Status::WrongSecret) return s;
    }
    if (has(kinds, UnlockKind::Pin)) {
        SecretBytes key;
        if (Status s = pinKey(id, false, key); s != Status::Ok) return Status::IoError;
        return vault.unlock(Unlock::pin(typed, key));
    }
    return Status::WrongSecret;
}

Status Store::openGuest(const std::string& id, PasswordVault& vault, bool& secureKeys) const {
    auto files = Vault::openFileKeyStore(folder(id));
    SecretBytes key;
    Status status = files->load(keyName(id), key);
    secureKeys = false;
    if (status == Status::NotFound) {
        const bool exists = vault.exists();
        if (auto system = systemKeys_()) {
            secureKeys = system->secure();
            status = exists ? system->load(keyName(id), key) : system->loadOrCreate(keyName(id), key);
        } else if (!exists) {
            status = files->loadOrCreate(keyName(id), key);
        } else {
            status = Status::IoError;   // the key store that has its key is not running
        }
    }
    if (status != Status::Ok) return status;
    status = vault.exists() ? vault.unlock(Unlock::device(key)) : vault.create(Unlock::device(key));
    // Two Guest windows started at once: the other one made it
    return status == Status::Exists ? vault.unlock(Unlock::device(key)) : status;
}

Status Store::changeSecret(const std::string& id, UnlockKind kind, const std::string& secret, PasswordVault& vault) const {
    SecretBytes key;
    if (kind == UnlockKind::Pin) {
        if (Status s = pinKey(id, true, key); s != Status::Ok) return s;
    }
    if (Status s = vault.setUnlock(kind == UnlockKind::Pin ? Unlock::pin(secret, key) : Unlock::passphrase(secret));
        s != Status::Ok) {
        return s;
    }
    Status s = vault.removeUnlock(kind == UnlockKind::Pin ? UnlockKind::Passphrase : UnlockKind::Pin);
    return s == Status::NotFound ? Status::Ok : s;
}

// ---------------------------------------------------------------------------
// Session
// ---------------------------------------------------------------------------

Session::Session(Store store, Info info) : store_(std::move(store)), info_(std::move(info)) {
    vault_ = std::make_unique<PasswordVault>(store_.vaultPath(info_.id), store_.kdfLogN());
}

Session::~Session() {
    if (work_.valid()) work_.wait();
}

Session::Phase Session::phase() const {
    return work_.valid() ? Phase::Working : opened_ ? Phase::Open : Phase::Locked;
}

void Session::start(std::function<Status()> work, bool opens) {
    if (work_.valid()) return;
    workOpens_ = opens;
    lockWhenDone_ = false;
    work_ = std::async(std::launch::async, std::move(work));
}

void Session::unlock(std::string typed) {
    start([this, typed = std::move(typed)]() mutable {
        Status s = store_.unlock(info_.id, typed, *vault_);
        Vault::wipe(typed);
        return s;
    }, true);
}

void Session::openGuest() {
    start([this]() { return store_.openGuest(info_.id, *vault_, secureKeys_); }, true);
}

void Session::changeSecret(std::string current, UnlockKind kind, std::string secret) {
    if (!opened_) return;
    start([this, current = std::move(current), kind, secret = std::move(secret)]() mutable {
        PasswordVault check(store_.vaultPath(info_.id), store_.kdfLogN());
        Status s = store_.unlock(info_.id, current, check);
        if (s == Status::Ok) s = store_.changeSecret(info_.id, kind, secret, *vault_);
        Vault::wipe(current);
        Vault::wipe(secret);
        return s;
    }, false);
}

void Session::newRecoveryKey(std::string current) {
    if (!opened_) return;
    start([this, current = std::move(current)]() mutable {
        PasswordVault check(store_.vaultPath(info_.id), store_.kdfLogN());
        Status s = store_.unlock(info_.id, current, check);
        if (s == Status::Ok) s = vault_->createRecoveryKey(recoveryKey_);
        Vault::wipe(current);
        return s;
    }, false);
}

void Session::lock() {
    opened_ = false;
    if (work_.valid()) { lockWhenDone_ = true; return; }   // the work has the vault
    vault_->lock();
    Vault::wipe(recoveryKey_);
}

std::optional<Status> Session::poll() {
    if (!work_.valid() || work_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return std::nullopt;
    Status status = work_.get();
    if (lockWhenDone_) {
        lock();
        return std::nullopt;   // nobody waits for it any more
    }
    if (workOpens_ && status == Status::Ok) opened_ = everOpened_ = true;
    return status;
}

std::string Session::takeRecoveryKey() {
    std::string key;
    if (!work_.valid()) key.swap(recoveryKey_);
    return key;
}

PasswordVault* Session::vault() { return phase() == Phase::Open ? vault_.get() : nullptr; }

}  // namespace ZepraBrowser::Accounts
