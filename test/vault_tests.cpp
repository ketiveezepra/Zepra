// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file vault_tests.cpp
 * @brief The password vault: what opens it and what does not, files that were
 *        changed or cut short, two browsers on one file, and the format itself
 *        against a file written by another implementation.
 */

#include <gtest/gtest.h>

#include "device_key_store.hpp"
#include "vault.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <thread>

using namespace ZepraBrowser::Vault;
namespace fs = std::filesystem;

namespace {

constexpr uint8_t kFast = 14;
const char kPass[] = "correct horse battery";
const char kSite[] = "https://example.com";

SecretBytes deviceKey(uint8_t fill) {
    SecretBytes key(kKeySize);
    std::fill_n(key.data(), key.size(), fill);
    return key;
}

std::string readAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void writeAll(const std::string& path, const std::string& data) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << data;
}

class VaultTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<int> next{0};
        dir = fs::temp_directory_path() /
              ("zepra-vault-" + std::to_string(std::random_device{}()) + "-" + std::to_string(next++));
        fs::create_directories(dir);
        path = (dir / "passwords.zpvault").string();
    }
    void TearDown() override { fs::remove_all(dir); }

    fs::path dir;
    std::string path;
};

}  // namespace

TEST_F(VaultTest, KeepsPasswordsAcrossRestarts) {
    const std::string odd("a\"b\\c\n\0d\xC3\xA9", 10);
    {
        PasswordVault v(path, kFast);
        EXPECT_FALSE(v.exists());
        ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
        EXPECT_EQ(v.save(kSite, "asha", odd, 100), Status::Ok);
        EXPECT_EQ(v.save(kSite, "", "no username", 200), Status::Ok);
        EXPECT_EQ(v.save("https://other.example", "asha", "x", 300), Status::Ok);
    }
    PasswordVault v(path, kFast);
    EXPECT_TRUE(v.entries().empty());
    ASSERT_EQ(v.unlock(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.entries().size(), 3u);
    auto found = v.find(kSite);
    ASSERT_EQ(found.size(), 2u);
    EXPECT_EQ(found[0].password, "no username");   // last used first
    EXPECT_EQ(found[1].password, odd);
    EXPECT_EQ(found[1].created, 100);
}

TEST_F(VaultTest, WrongPassphraseOpensNothing) {
    PasswordVault made(path, kFast);
    ASSERT_EQ(made.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(made.save(kSite, "asha", "secret"), Status::Ok);
    PasswordVault v(path, kFast);
    for (const char* wrong : {"", "correct horse batterz", "Correct horse battery", "correct horse battery "}) {
        EXPECT_EQ(v.unlock(Unlock::passphrase(wrong)), Status::WrongSecret) << wrong;
        EXPECT_FALSE(v.unlocked());
        EXPECT_TRUE(v.entries().empty());
    }
    EXPECT_EQ(v.unlock(Unlock::pin("123456", deviceKey(1))), Status::NotFound);
}

TEST_F(VaultTest, LockedVaultGivesAndTakesNothing) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save(kSite, "asha", "secret"), Status::Ok);
    const std::string id = v.entries()[0].id, before = readAll(path);
    v.lock();
    EXPECT_FALSE(v.unlocked());
    EXPECT_TRUE(v.entries().empty());
    std::string recovery;
    EXPECT_EQ(v.save(kSite, "b", "c"), Status::Locked);
    EXPECT_EQ(v.remove(id), Status::Locked);
    EXPECT_EQ(v.markUsed(id), Status::Locked);
    EXPECT_EQ(v.refresh(), Status::Locked);
    EXPECT_EQ(v.setUnlock(Unlock::passphrase("another passphrase")), Status::Locked);
    EXPECT_EQ(v.createRecoveryKey(recovery), Status::Locked);
    EXPECT_TRUE(recovery.empty());
    EXPECT_EQ(readAll(path), before);
}

TEST_F(VaultTest, FileShowsNoSiteNameOrPassword) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    const auto empty = fs::file_size(path);
    ASSERT_EQ(v.save(kSite, "asha-the-user", "hunter2-hunter2"), Status::Ok);
    const std::string file = readAll(path);
    for (const char* text : {"example", "asha", "hunter2", "correct horse"}) EXPECT_EQ(file.find(text), std::string::npos) << text;
    EXPECT_EQ(fs::file_size(path), empty);   // nor how many there are
    // The same content is never sealed the same way twice
    ASSERT_EQ(v.save(kSite, "asha-the-user", "hunter2-hunter2", v.entries()[0].lastUsed), Status::Ok);
    EXPECT_NE(readAll(path), file);
#ifndef _WIN32
    EXPECT_EQ(fs::status(path).permissions(), fs::perms::owner_read | fs::perms::owner_write);
#endif
    EXPECT_FALSE(fs::exists(path + ".tmp"));
}

TEST_F(VaultTest, EveryChangedByteIsNoticed) {
    PasswordVault made(path, kFast);
    ASSERT_EQ(made.create(Unlock::device(deviceKey(1))), Status::Ok);   // no slow step
    ASSERT_EQ(made.save(kSite, "asha", "secret"), Status::Ok);
    const std::string good = readAll(path);
    for (size_t i = 0; i < good.size(); ++i) {
        std::string bad = good;
        bad[i] = static_cast<char>(bad[i] ^ (1 << (i % 8)));
        writeAll(path, bad);
        PasswordVault v(path, kFast);
        ASSERT_NE(v.unlock(Unlock::device(deviceKey(1))), Status::Ok) << "byte " << i;
        ASSERT_FALSE(v.unlocked());
    }
}

TEST_F(VaultTest, CutOrForeignFilesAreRefused) {
    PasswordVault made(path, kFast);
    ASSERT_EQ(made.create(Unlock::device(deviceKey(1))), Status::Ok);
    const std::string good = readAll(path);
    for (size_t size = 0; size < good.size(); size += size < 200 ? 1 : 97) {
        writeAll(path, good.substr(0, size));
        PasswordVault v(path, kFast);
        ASSERT_NE(v.unlock(Unlock::device(deviceKey(1))), Status::Ok) << size;
    }
    writeAll(path, good + "x");
    EXPECT_EQ(PasswordVault(path, kFast).unlock(Unlock::device(deviceKey(1))), Status::Damaged);
    writeAll(path, "not a vault");
    EXPECT_EQ(PasswordVault(path, kFast).unlock(Unlock::device(deviceKey(1))), Status::Damaged);
    std::string newer = good;
    newer[7] = 2;
    writeAll(path, newer);
    EXPECT_EQ(PasswordVault(path, kFast).unlock(Unlock::device(deviceKey(1))), Status::Unsupported);
    fs::remove(path);
    EXPECT_EQ(PasswordVault(path, kFast).unlock(Unlock::device(deviceKey(1))), Status::NotFound);
}

TEST_F(VaultTest, DamagedFileIsNeverOverwritten) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    std::string bad = readAll(path);
    bad.back() = static_cast<char>(bad.back() ^ 1);
    writeAll(path, bad);
    EXPECT_EQ(v.save(kSite, "asha", "secret"), Status::Damaged);
    EXPECT_EQ(readAll(path), bad);
    EXPECT_TRUE(v.entries().empty());
    EXPECT_EQ(PasswordVault(path, kFast).create(Unlock::passphrase(kPass)), Status::Exists);
    EXPECT_EQ(readAll(path), bad);
}

TEST_F(VaultTest, PinNeedsThisDevicesKey) {
    PasswordVault made(path, kFast);
    ASSERT_EQ(made.create(Unlock::pin("482915", deviceKey(1))), Status::Ok);
    PasswordVault v(path, kFast);
    EXPECT_EQ(v.unlock(Unlock::pin("482915", deviceKey(2))), Status::WrongSecret);
    EXPECT_EQ(v.unlock(Unlock::pin("482915", {})), Status::WrongSecret);
    EXPECT_EQ(v.unlock(Unlock::pin("482916", deviceKey(1))), Status::WrongSecret);
    EXPECT_EQ(v.unlock(Unlock::device(deviceKey(1))), Status::NotFound);
    EXPECT_EQ(v.unlock(Unlock::pin("482915", deviceKey(1))), Status::Ok);
}

TEST_F(VaultTest, ShortSecretsAreRefused) {
    PasswordVault v(path, kFast);
    EXPECT_EQ(v.create(Unlock::passphrase("elevenchars")), Status::WeakSecret);
    EXPECT_EQ(v.create(Unlock::pin("12345", deviceKey(1))), Status::WeakSecret);
    EXPECT_FALSE(v.exists());
    ASSERT_EQ(v.create(Unlock::passphrase("twelve chars")), Status::Ok);
    EXPECT_EQ(v.setUnlock(Unlock::passphrase("short")), Status::WeakSecret);
    EXPECT_EQ(PasswordVault(path, kFast).unlock(Unlock::passphrase("twelve chars")), Status::Ok);
}

TEST_F(VaultTest, ChangingThePassphraseEndsTheOldOne) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save(kSite, "asha", "secret"), Status::Ok);
    ASSERT_EQ(v.setUnlock(Unlock::passphrase("a brand new phrase")), Status::Ok);
    PasswordVault again(path, kFast);
    EXPECT_EQ(again.unlock(Unlock::passphrase(kPass)), Status::WrongSecret);
    ASSERT_EQ(again.unlock(Unlock::passphrase("a brand new phrase")), Status::Ok);
    EXPECT_EQ(again.find(kSite).at(0).password, "secret");
}

TEST_F(VaultTest, WaysToOpenCanBeAddedAndRemovedButNotTheLast) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    EXPECT_EQ(v.removeUnlock(UnlockKind::Passphrase), Status::LastUnlock);
    EXPECT_EQ(v.removeUnlock(UnlockKind::Pin), Status::NotFound);
    ASSERT_EQ(v.setUnlock(Unlock::pin("482915", deviceKey(1))), Status::Ok);
    EXPECT_EQ(PasswordVault(path, kFast).unlockKinds(),
              (std::vector<UnlockKind>{UnlockKind::Passphrase, UnlockKind::Pin}));
    ASSERT_EQ(v.removeUnlock(UnlockKind::Passphrase), Status::Ok);
    PasswordVault again(path, kFast);
    EXPECT_EQ(again.unlock(Unlock::passphrase(kPass)), Status::NotFound);
    EXPECT_EQ(again.unlock(Unlock::pin("482915", deviceKey(1))), Status::Ok);
}

TEST_F(VaultTest, RecoveryKeyOpensTheVaultHoweverItIsTyped) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save(kSite, "asha", "secret"), Status::Ok);
    std::string first, key;
    ASSERT_EQ(v.createRecoveryKey(first), Status::Ok);
    ASSERT_EQ(v.createRecoveryKey(key), Status::Ok);
    EXPECT_EQ(key.size(), 44u);   // nine groups of four
    PasswordVault again(path, kFast);
    EXPECT_EQ(again.unlock(Unlock::recovery(first)), Status::WrongSecret);   // replaced
    std::string typed;
    for (char c : key) {
        if (c == '-') typed += ' ';
        else if (c == '0') typed += 'o';
        else if (c == '1') typed += 'l';
        else typed += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    EXPECT_TRUE(isRecoveryKey(typed));
    ASSERT_EQ(again.unlock(Unlock::recovery(typed)), Status::Ok);
    EXPECT_EQ(again.entries().size(), 1u);
    // One wrong character is told apart from a wrong key
    int missed = 0;
    for (size_t i = 0; i < key.size(); ++i) {
        if (key[i] == '-') continue;
        std::string wrong = key;
        wrong[i] = key[i] == 'A' ? 'B' : 'A';
        missed += isRecoveryKey(wrong);
    }
    EXPECT_EQ(missed, 0);
    EXPECT_FALSE(isRecoveryKey(""));
    EXPECT_FALSE(isRecoveryKey(key + "0"));
}

TEST_F(VaultTest, SavingAgainReplacesThePassword) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save(kSite, "asha", "one", 100), Status::Ok);
    const std::string id = v.entries()[0].id;
    ASSERT_EQ(v.save(kSite, "asha", "one", 200), Status::Ok);
    EXPECT_EQ(v.entries()[0].changed, 100);
    ASSERT_EQ(v.save(kSite, "asha", "two", 300), Status::Ok);
    ASSERT_EQ(v.entries().size(), 1u);
    EXPECT_EQ(v.entries()[0].id, id);
    EXPECT_EQ(v.entries()[0].password, "two");
    EXPECT_EQ(v.entries()[0].created, 100);
    EXPECT_EQ(v.entries()[0].changed, 300);
    ASSERT_EQ(v.markUsed(id, 400), Status::Ok);
    EXPECT_EQ(v.entries()[0].lastUsed, 400);
    EXPECT_EQ(v.remove("nothing"), Status::NotFound);
    ASSERT_EQ(v.remove(id), Status::Ok);
    ASSERT_EQ(v.refresh(), Status::Ok);
    EXPECT_TRUE(v.entries().empty());
}

TEST_F(VaultTest, PasswordsAreFoundOnlyForTheirExactSite) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save("https://example.com:8443", "asha", "secret"), Status::Ok);
    for (const char* other : {"https://example.com", "https://www.example.com:8443", "https://example.com:844",
                              "http://example.com:8443", "https://example.com.evil.net", "https://example.com:8443/", ""}) {
        EXPECT_TRUE(v.find(other).empty()) << other;
    }
    EXPECT_EQ(v.find("https://example.com:8443").size(), 1u);
    EXPECT_EQ(v.save("http://example.com", "asha", "secret"), Status::InvalidSite);
}

TEST(VaultSites, OnlyExactHttpsOriginsAreSavable) {
    for (const char* good : {"https://example.com", "https://a-b.example.co.in", "https://xn--bcher-kva.example",
                             "https://example.com:8443", "https://192.0.2.1", "https://[2001:db8::1]:444"}) {
        EXPECT_TRUE(isSavableSite(good)) << good;
    }
    for (const char* bad : {"", "https://", "http://example.com", "HTTPS://example.com", "https://Example.com",
                            "https://example.com/", "https://example.com:443", "https://example.com:", "https://example.com:0",
                            "https://example.com:65536", "https://example.com:80a", "https://good.com@evil.com", "https://a b.com",
                            "https://example.com?x", "https://example.com#x", "https://a..com", "https://.com", "https://[]",
                            "https://[::1", "https://[::1]x", "null", "file://", "https://b\xC3\xBC.de"}) {
        EXPECT_FALSE(isSavableSite(bad)) << bad;
    }
}

TEST_F(VaultTest, TwoBrowsersLoseNothing) {
    { PasswordVault v(path, kFast); ASSERT_EQ(v.create(Unlock::device(deviceKey(1))), Status::Ok); }
    std::atomic<int> failed{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            PasswordVault v(path, kFast);
            if (v.unlock(Unlock::device(deviceKey(1))) != Status::Ok) { ++failed; return; }
            for (int i = 0; i < 10; ++i) {
                if (v.save(kSite, std::to_string(t) + "-" + std::to_string(i), "p") != Status::Ok) ++failed;
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(failed, 0);
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.unlock(Unlock::device(deviceKey(1))), Status::Ok);
    EXPECT_EQ(v.entries().size(), 40u);
}

#ifndef _WIN32
TEST_F(VaultTest, FailedWriteKeepsTheOldVault) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::passphrase(kPass)), Status::Ok);
    ASSERT_EQ(v.save(kSite, "asha", "one"), Status::Ok);
    const std::string before = readAll(path);
    fs::create_directories(path + ".tmp/in-the-way");   // the temporary file cannot be made
    EXPECT_EQ(v.save(kSite, "asha", "two"), Status::IoError);
    EXPECT_EQ(readAll(path), before);
    EXPECT_EQ(v.entries().at(0).password, "one");       // memory still says what the file says
}
#endif

TEST_F(VaultTest, ManyEntries) {
    PasswordVault v(path, kFast);
    ASSERT_EQ(v.create(Unlock::device(deviceKey(1))), Status::Ok);
    ASSERT_EQ(v.save(kSite, "long", std::string(100000, 'x')), Status::Ok);
    for (int i = 0; i < 200; ++i) ASSERT_EQ(v.save("https://s" + std::to_string(i) + ".example", "u", "p"), Status::Ok);
    PasswordVault again(path, kFast);
    ASSERT_EQ(again.unlock(Unlock::device(deviceKey(1))), Status::Ok);
    EXPECT_EQ(again.entries().size(), 201u);
    EXPECT_EQ(again.find(kSite).at(0).password.size(), 100000u);
}

// Written by a separate Python program from the format's description. If this fails,
// vaults that users already have can no longer be opened
TEST_F(VaultTest, OpensAVersion1File) {
    fs::copy_file(fs::path(VAULT_TEST_RESOURCES) / "v1.zpvault", path);
    const Unlock ways[] = {Unlock::passphrase("correct horse \xC3\xA9"), Unlock::pin("482915", deviceKey(7)),
                           Unlock::device(deviceKey(7)), Unlock::recovery("000G-40R4-0M30-E209-185G-R38E-1W81-24GK-AXK9")};
    for (const Unlock& way : ways) {
        PasswordVault v(path, kFast);
        ASSERT_EQ(v.unlock(way), Status::Ok) << int(way.kind);
        ASSERT_EQ(v.entries().size(), 1u);
        const Entry& e = v.entries()[0];
        EXPECT_EQ(e.id, "00ff");
        EXPECT_EQ(e.site, kSite);
        EXPECT_EQ(e.username, "zo\xC3\xAB");
        EXPECT_EQ(e.password, "a\"b\\c\n");
        EXPECT_EQ(e.created, 1000);
        EXPECT_EQ(e.changed, 2000);
        EXPECT_EQ(e.lastUsed, 3000);
    }
}

TEST(VaultPasswords, GeneratedPasswordsAreMixedAndDiffer) {
    std::set<std::string> seen;
    for (int i = 0; i < 300; ++i) {
        std::string p = generatePassword(i % 2 ? 8 : 24, i % 3 != 0);
        EXPECT_EQ(p.size(), i % 2 ? 8u : 24u);
        EXPECT_TRUE(std::any_of(p.begin(), p.end(), [](char c) { return c >= 'a' && c <= 'z'; }));
        EXPECT_TRUE(std::any_of(p.begin(), p.end(), [](char c) { return c >= 'A' && c <= 'Z'; }));
        EXPECT_TRUE(std::any_of(p.begin(), p.end(), [](char c) { return c >= '0' && c <= '9'; }));
        bool symbol = std::any_of(p.begin(), p.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); });
        EXPECT_EQ(symbol, i % 3 != 0);
        EXPECT_TRUE(seen.insert(p).second);
    }
    EXPECT_EQ(generatePassword(1).size(), 8u);
}

// ---- where the device's key is kept --------------------------------------------------

namespace {
void checkKeyStore(DeviceKeyStore& store) {
    SecretBytes key, again;
    EXPECT_EQ(store.load("test-account", key), Status::NotFound);
    EXPECT_EQ(store.erase("test-account"), Status::NotFound);
    ASSERT_EQ(store.loadOrCreate("test-account", key), Status::Ok);
    EXPECT_EQ(key.size(), kKeySize);
    ASSERT_EQ(store.loadOrCreate("test-account", again), Status::Ok);
    EXPECT_TRUE(key == again);
    ASSERT_EQ(store.loadOrCreate("test-other", again), Status::Ok);
    EXPECT_FALSE(key == again);
    ASSERT_EQ(store.store("test-account", deviceKey(0x0F)), Status::Ok);
    ASSERT_EQ(store.load("test-account", again), Status::Ok);
    EXPECT_TRUE(again == deviceKey(0x0F));
    EXPECT_EQ(store.erase("test-account"), Status::Ok);
    EXPECT_EQ(store.erase("test-other"), Status::Ok);
    EXPECT_EQ(store.load("test-account", key), Status::NotFound);
    EXPECT_NE(store.store("../escape", deviceKey(1)), Status::Ok);
    EXPECT_NE(store.store("test-account", SecretBytes(5)), Status::Ok);
}
}  // namespace

TEST_F(VaultTest, FileKeyStore) {
    auto store = openFileKeyStore((dir / "keys").string());
    EXPECT_FALSE(store->secure());
    checkKeyStore(*store);
    // A damaged key is an error, not a reason to make a new one
    writeAll((dir / "keys" / "test-account.key").string(), "short");
    SecretBytes key;
    EXPECT_EQ(store->loadOrCreate("test-account", key), Status::IoError);
#ifndef _WIN32
    ASSERT_EQ(store->store("test-account", deviceKey(1)), Status::Ok);
    EXPECT_EQ(fs::status(dir / "keys" / "test-account.key").permissions(), fs::perms::owner_read | fs::perms::owner_write);
#endif
}

// Writes to the system's key store, so only where it is a throwaway one:
// tools/vault/test-key-store.sh starts one and sets the variable
TEST(VaultKeyStore, SystemKeyStore) {
    if (!std::getenv("ZEPRA_TEST_SYSTEM_KEY_STORE")) GTEST_SKIP() << "needs a throwaway key store";
    auto store = openSystemKeyStore();
    ASSERT_NE(store, nullptr);
    EXPECT_TRUE(store->secure());
    checkKeyStore(*store);
}
