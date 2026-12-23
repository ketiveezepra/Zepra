// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Where a device's own 32-byte vault key is kept (UnlockKind::Pin and Device).
#pragma once

#include "vault.hpp"

#include <memory>
#include <optional>
#include <string>

namespace ZepraBrowser::Vault {

class DeviceKeyStore {
public:
    virtual ~DeviceKeyStore() = default;

    /// Whether the system guards the keys (it encrypts them under the user's login).
    /// When false they lie in a file beside the vault, and whoever copies both can
    /// open a Guest vault and guess a PIN: do not offer a PIN then.
    virtual bool secure() const = 0;

    /// `Ok` and the key, `NotFound` when there is none, `IoError` when the store does
    /// not answer or the user refused. `account` is letters, digits, '-' and '_'.
    virtual Status load(const std::string& account, SecretBytes& key) = 0;
    virtual Status store(const std::string& account, const SecretBytes& key) = 0;
    virtual Status erase(const std::string& account) = 0;

    /// The account's key, made and stored when there is none yet. A store that does
    /// not answer is an error, never a reason for a new key: that would shut the
    /// user out of the vault the old one opens.
    Status loadOrCreate(const std::string& account, SecretBytes& key);
};

/// Keys in files only the user can read
std::unique_ptr<DeviceKeyStore> openFileKeyStore(const std::string& folder);

/// The system's key store, or null when there is none. Linux: the Secret Service
/// (GNOME Keyring, KWallet) through libsecret. Its calls can wait for the user to
/// answer a prompt, so make them off the UI thread. macOS and Windows: not yet.
std::unique_ptr<DeviceKeyStore> openSystemKeyStore();

}  // namespace ZepraBrowser::Vault
