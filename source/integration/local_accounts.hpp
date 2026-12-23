// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The accounts on this computer. Each has a folder of its own and runs in a
// process of its own, so history, bookmarks, cookies and passwords never mix:
//
//   Main   the profile the browser always had, where a Ketivee sign-in lives.
//          Its folder is the profile folder itself; it cannot be removed.
//   Local  opened with a PIN or passphrase; Ketivee is told nothing about it.
//   Guest  open to anyone using this computer. One at most.
//
// The lock protects the password vault, which is encrypted. The other files of a
// Local account are ordinary files: someone who can read the user's files can read
// them. Nothing here draws.
#pragma once

#include "vault.hpp"
#include "device_key_store.hpp"

#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ZepraBrowser::Accounts {

enum class Kind { Main, Local, Guest };

inline constexpr const char* kMainId = "main";

/// Vault::Status under a name that X11 has no macro for
using AccountStatus = Vault::Status;

struct Info {
    std::string id = kMainId;   // "main", or 16 random hex digits
    Kind kind = Kind::Main;
    std::string name;
};

/// The system's key store or null; tests pass their own
using KeyStoreOpener = std::function<std::unique_ptr<Vault::DeviceKeyStore>()>;

// ---------------------------------------------------------------------------
// The accounts on disk
// ---------------------------------------------------------------------------

/// Held by a browser for as long as it uses an account. Several may hold one
/// account; erase() needs that none does.
class InUse {
public:
    InUse() = default;
    /// `alone`: only when nobody else holds it
    InUse(const std::string& folder, bool alone);
    ~InUse();
    InUse(InUse&& other) noexcept;
    InUse& operator=(InUse&& other) noexcept;
    bool held() const;

private:
    void* handle_ = nullptr;
};

/// The accounts under one profile folder. Every call reads the disk: other
/// windows add and remove accounts too.
class Store {
public:
    explicit Store(std::string baseFolder, KeyStoreOpener systemKeys = Vault::openSystemKeyStore, uint8_t kdfLogN = 17);

    /// Main first, then Local accounts by name, then Guest
    std::vector<Info> all() const;
    std::optional<Info> find(const std::string& id) const;
    std::string folder(const std::string& id) const;
    std::string vaultPath(const std::string& id) const { return folder(id) + "/passwords.zpvault"; }

    /// The account to open when none is asked for
    std::string lastUsed() const;
    void setLastUsed(const std::string& id);

    /// Whether a PIN can be offered here. May wait for the system: not on the UI thread
    bool canUsePin() const;
    /// Makes a Local account with its vault. `recoveryKey` is to be shown once.
    /// Slow (the vault's scrypt): not on the UI thread
    Vault::Status createLocal(const std::string& name, Vault::UnlockKind kind, const std::string& secret,
                              Info& made, std::string& recoveryKey);
    /// The Guest account, made when there is none yet
    Vault::Status guest(Info& made);

    /// Whether a browser has it open
    bool inUse(const std::string& id) const;
    /// Deletes a Local or Guest account and everything in it. False when it is
    /// Main, open somewhere, or could not be deleted. Files in Downloads stay
    bool erase(const std::string& id);
    /// Makes the next eraseRequested() erase it: an open account cannot be erased
    bool requestErase(const std::string& id);
    void eraseRequested();

    /// Opens the vault of a Local account with what was typed: its PIN, its
    /// passphrase or its recovery key. Slow
    Vault::Status unlock(const std::string& id, const std::string& typed, Vault::PasswordVault& vault) const;
    /// Opens Guest's vault, making it the first time. Slow. `secureKeys` tells
    /// whether the system guards its key, or only a file beside it does
    Vault::Status openGuest(const std::string& id, Vault::PasswordVault& vault, bool& secureKeys) const;
    /// Makes `kind` with `secret` the way to open the vault, instead of an earlier
    /// PIN or passphrase. The recovery key stays. Slow
    Vault::Status changeSecret(const std::string& id, Vault::UnlockKind kind, const std::string& secret,
                               Vault::PasswordVault& vault) const;

    uint8_t kdfLogN() const { return kdfLogN_; }

private:
    std::optional<Info> read(const std::string& id) const;
    Vault::Status makeFolder(const std::string& id) const;
    bool finishFolder(const Info& info) const;
    Vault::Status pinKey(const std::string& id, bool make, Vault::SecretBytes& key) const;

    std::string base_;
    KeyStoreOpener systemKeys_;
    uint8_t kdfLogN_;
};

/// The name as it is kept: one line, trimmed, at most 40 characters
std::string cleanName(const std::string& name);

/// The value of --account=<id> among the arguments, "" when absent
std::string accountArgument(int argc, char** argv);
/// The first argument that is not an option (a URL or file), or null
const char* pageArgument(int argc, char** argv);

// ---------------------------------------------------------------------------
// The account a browser window is for
// ---------------------------------------------------------------------------

/// Locks and opens one account. Slow work runs on a thread of its own; call
/// everything here from the UI thread and poll() every frame.
class Session {
public:
    enum class Phase { Locked, Working, Open };

    Session(Store store, Info info);
    ~Session();

    const Info& info() const { return info_; }
    Phase phase() const;
    /// A Local account whose vault is not open: the window shows nothing of it
    bool locked() const { return info_.kind == Kind::Local && !opened_; }
    /// Whether it has been open since the window was
    bool everOpened() const { return everOpened_; }

    void unlock(std::string typed);          // Local
    void openGuest();                        // Guest
    /// Checks `current` (PIN, passphrase or recovery key), then replaces the PIN or passphrase
    void changeSecret(std::string current, Vault::UnlockKind kind, std::string secret);
    /// Makes a new recovery key after checking `current`; takeRecoveryKey() has it then
    void newRecoveryKey(std::string current);
    void lock();

    /// Takes in finished work: its result, once
    std::optional<Vault::Status> poll();
    std::string takeRecoveryKey();
    /// False when Guest's key lies in a file because the system has no key store
    bool secureKeys() const { return secureKeys_; }

    /// The open vault; null while locked or working
    Vault::PasswordVault* vault();

private:
    void start(std::function<Vault::Status()> work, bool opens);

    Store store_;
    Info info_;
    std::unique_ptr<Vault::PasswordVault> vault_;
    std::future<Vault::Status> work_;
    bool workOpens_ = false;
    bool lockWhenDone_ = false;
    bool opened_ = false;
    bool everOpened_ = false;
    bool secureKeys_ = true;
    std::string recoveryKey_;
};

}  // namespace ZepraBrowser::Accounts
