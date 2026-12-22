// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "device_key_store.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;

namespace ZepraBrowser::Vault {

namespace {

bool validAccount(const std::string& account) {
    return !account.empty() && account.size() <= 64 && std::all_of(account.begin(), account.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

}  // namespace

Status DeviceKeyStore::loadOrCreate(const std::string& account, SecretBytes& key) {
    Status status = load(account, key);
    if (status != Status::NotFound) return status;
    SecretBytes fresh(kKeySize);
    if (RAND_bytes(fresh.data(), static_cast<int>(fresh.size())) != 1) return Status::CryptoFailure;
    if (Status s = store(account, fresh); s != Status::Ok) return s;
    // Read back: a vault must not depend on a key the store did not keep
    SecretBytes kept;
    if (load(account, kept) != Status::Ok || !(kept == fresh)) return Status::IoError;
    key = std::move(fresh);
    return Status::Ok;
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

namespace {

class FileKeyStore : public DeviceKeyStore {
public:
    explicit FileKeyStore(std::string folder) : folder_(std::move(folder)) {}
    bool secure() const override { return false; }

    Status load(const std::string& account, SecretBytes& key) override {
        if (!validAccount(account)) return Status::NotFound;
        std::error_code ec;
        fs::path file = path(account);
        if (!fs::exists(file, ec)) return ec ? Status::IoError : Status::NotFound;
        std::ifstream in(file, std::ios::binary);
        SecretBytes out(kKeySize);
        if (!in.read(reinterpret_cast<char*>(out.data()), kKeySize) || in.peek() != std::ifstream::traits_type::eof()) {
            return Status::IoError;
        }
        key = std::move(out);
        return Status::Ok;
    }

    Status store(const std::string& account, const SecretBytes& key) override {
        if (!validAccount(account) || key.size() != kKeySize) return Status::IoError;
        std::error_code ec;
        fs::create_directories(toPath(folder_), ec);
        fs::path file = path(account), temp = file;
        temp += ".tmp";
        fs::remove(temp, ec);
#if defined(_WIN32)
        bool ok = false;   // the profile folder is already the user's own
        { std::ofstream out(temp, std::ios::binary); ok = out.write(reinterpret_cast<const char*>(key.data()), kKeySize) && out.flush(); }
#else
        int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return Status::IoError;
        bool ok = ::write(fd, key.data(), kKeySize) == static_cast<ssize_t>(kKeySize) && ::fsync(fd) == 0;
        ok = ::close(fd) == 0 && ok;
#endif
        if (ok) fs::rename(temp, file, ec);
        if (!ok || ec) { fs::remove(temp, ec); return Status::IoError; }
        return Status::Ok;
    }

    Status erase(const std::string& account) override {
        if (!validAccount(account)) return Status::NotFound;
        std::error_code ec;
        bool removed = fs::remove(path(account), ec);
        return ec ? Status::IoError : removed ? Status::Ok : Status::NotFound;
    }

private:
    static fs::path toPath(const std::string& utf8) { return fs::path(std::u8string(utf8.begin(), utf8.end())); }
    fs::path path(const std::string& account) const { return toPath(folder_) / (account + ".key"); }
    std::string folder_;
};

}  // namespace

std::unique_ptr<DeviceKeyStore> openFileKeyStore(const std::string& folder) {
    return std::make_unique<FileKeyStore>(folder);
}

// ---------------------------------------------------------------------------
// Linux: the Secret Service, through libsecret's simple password calls
// ---------------------------------------------------------------------------

#if defined(__linux__)

namespace {

// From libsecret's and GLib's stable public ABI
struct GErrorView { uint32_t domain; int code; char* message; };
struct SecretSchemaAttribute { const char* name; int type; };
struct SecretSchema {
    const char* name;
    int flags;
    SecretSchemaAttribute attributes[32];
    int reserved;
    void* reserved1[7];
};

const SecretSchema kSchema = {"com.ketivee.zepra.vault", 0, {{"account", 0}, {nullptr, 0}}, 0, {}};

struct LibSecret {
    int (*store)(const SecretSchema*, const char*, const char*, const char*, void*, GErrorView**, ...) = nullptr;
    char* (*lookup)(const SecretSchema*, void*, GErrorView**, ...) = nullptr;
    int (*clear)(const SecretSchema*, void*, GErrorView**, ...) = nullptr;
    void (*freePassword)(char*) = nullptr;   // erases it first
    void (*clearError)(GErrorView**) = nullptr;

    bool load() {
        void* lib = dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL);
        void* glib = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib || !glib) return false;   // both stay loaded: GLib cannot be unloaded
        auto get = [](void* from, const char* name, auto& to) {
            to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(dlsym(from, name));
            return to != nullptr;
        };
        return get(lib, "secret_password_store_sync", store) && get(lib, "secret_password_lookup_sync", lookup) &&
               get(lib, "secret_password_clear_sync", clear) && get(lib, "secret_password_free", freePassword) &&
               get(glib, "g_clear_error", clearError);
    }
};

class SecretServiceStore : public DeviceKeyStore {
public:
    explicit SecretServiceStore(LibSecret lib) : lib_(lib) {}
    bool secure() const override { return true; }

    Status load(const std::string& account, SecretBytes& key) override {
        if (!validAccount(account)) return Status::NotFound;
        GErrorView* error = nullptr;
        char* text = lib_.lookup(&kSchema, nullptr, &error, "account", account.c_str(), nullptr);
        if (failed(error)) return Status::IoError;
        if (!text) return Status::NotFound;
        SecretBytes out(kKeySize);
        size_t n = 0;
        bool ok = true;
        for (; ok && text[n]; ++n) {
            char c = text[n];
            int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            ok = v >= 0 && n < 2 * kKeySize;
            if (ok) out.data()[n / 2] = static_cast<uint8_t>(out.data()[n / 2] << 4 | v);
        }
        lib_.freePassword(text);
        if (!ok || n != 2 * kKeySize) return Status::IoError;
        key = std::move(out);
        return Status::Ok;
    }

    Status store(const std::string& account, const SecretBytes& key) override {
        if (!validAccount(account) || key.size() != kKeySize) return Status::IoError;
        std::string hex;   // the store holds text
        hex.reserve(2 * kKeySize);
        for (size_t i = 0; i < key.size(); ++i) {
            hex += "0123456789abcdef"[key.data()[i] >> 4];
            hex += "0123456789abcdef"[key.data()[i] & 15];
        }
        GErrorView* error = nullptr;
        int ok = lib_.store(&kSchema, "default", "Zepra password vault", hex.c_str(), nullptr, &error,
                            "account", account.c_str(), nullptr);
        wipe(hex);
        return !failed(error) && ok ? Status::Ok : Status::IoError;
    }

    Status erase(const std::string& account) override {
        if (!validAccount(account)) return Status::NotFound;
        GErrorView* error = nullptr;
        int removed = lib_.clear(&kSchema, nullptr, &error, "account", account.c_str(), nullptr);
        if (failed(error)) return Status::IoError;
        return removed ? Status::Ok : Status::NotFound;
    }

private:
    bool failed(GErrorView*& error) {
        if (!error) return false;
        lib_.clearError(&error);
        return true;
    }
    LibSecret lib_;
};

}  // namespace

std::unique_ptr<DeviceKeyStore> openSystemKeyStore() {
    LibSecret lib;
    if (!lib.load()) return nullptr;
    auto store = std::make_unique<SecretServiceStore>(lib);
    SecretBytes none;   // the library can be there with no key store running
    if (store->load("probe", none) == Status::IoError) return nullptr;
    return store;
}

#else

std::unique_ptr<DeviceKeyStore> openSystemKeyStore() { return nullptr; }

#endif

}  // namespace ZepraBrowser::Vault
