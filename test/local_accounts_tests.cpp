// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file local_accounts_tests.cpp
 * @brief The accounts on this computer: that they stay apart, what opens a
 *        Local account and Guest, and that erasing one deletes that one only.
 */

#include <gtest/gtest.h>

#include "local_accounts.hpp"
#include "user_data.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <thread>

using namespace ZepraBrowser;
using namespace ZepraBrowser::Accounts;
using Vault::Status;
using Vault::UnlockKind;
namespace fs = std::filesystem;

namespace {

const char kPass[] = "correct horse battery";

struct FakeKeys {
    std::map<std::string, Vault::SecretBytes> keys;
    bool present = true;
    bool answers = true;
};

class FakeKeyStore : public Vault::DeviceKeyStore {
public:
    explicit FakeKeyStore(FakeKeys& to) : to_(to) {}
    bool secure() const override { return true; }
    Status load(const std::string& account, Vault::SecretBytes& key) override {
        if (!to_.answers) return Status::IoError;
        auto it = to_.keys.find(account);
        if (it == to_.keys.end()) return Status::NotFound;
        key = it->second;
        return Status::Ok;
    }
    Status store(const std::string& account, const Vault::SecretBytes& key) override {
        if (!to_.answers) return Status::IoError;
        to_.keys[account] = key;
        return Status::Ok;
    }
    Status erase(const std::string& account) override { return to_.keys.erase(account) ? Status::Ok : Status::NotFound; }

private:
    FakeKeys& to_;
};

class LocalAccounts : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<int> next{0};
        base = fs::temp_directory_path() /
               ("zepra-accounts-" + std::to_string(std::random_device{}()) + "-" + std::to_string(next++));
        fs::create_directories(base);
        std::ofstream(base / "history.tsv") << "the owner's history";
    }
    void TearDown() override { fs::remove_all(base); }

    Store store() {
        return Store(base.string(), [this]() -> std::unique_ptr<Vault::DeviceKeyStore> {
            if (!keys.present) return nullptr;
            return std::make_unique<FakeKeyStore>(keys);
        }, 14);
    }
    Info makeLocal(const std::string& name, UnlockKind kind = UnlockKind::Passphrase, const std::string& secret = kPass) {
        Info info;
        EXPECT_EQ(store().createLocal(name, kind, secret, info, recovery), Status::Ok);
        return info;
    }
    Status open(const Info& info, const std::string& typed) {
        Vault::PasswordVault vault(store().vaultPath(info.id), 14);
        return store().unlock(info.id, typed, vault);
    }
    static std::optional<Status> finish(Session& session) {
        for (int i = 0; i < 2000 && session.phase() == Session::Phase::Working; ++i) {
            if (auto s = session.poll()) return s;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::nullopt;
    }

    fs::path base;
    FakeKeys keys;
    std::string recovery;
};

}  // namespace

TEST_F(LocalAccounts, TheOldProfileIsTheMainAccount) {
    auto all = store().all();
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(all[0].id, "main");
    EXPECT_EQ(all[0].kind, Kind::Main);
    EXPECT_EQ(store().folder("main"), base.string());
    EXPECT_EQ(store().lastUsed(), "main");
}

TEST_F(LocalAccounts, EachAccountHasItsOwnPrivateFolder) {
    Info work = makeLocal("  Work\n account "), home = makeLocal("Home"), guest;
    ASSERT_EQ(store().guest(guest), Status::Ok);
    auto all = store().all();
    ASSERT_EQ(all.size(), 4u);
    EXPECT_EQ(all[1].name, "Home");
    EXPECT_EQ(all[2].name, "Work account");
    EXPECT_EQ(all[3].kind, Kind::Guest);
    std::set<std::string> folders;
    for (const Info& info : all) {
        folders.insert(store().folder(info.id));
        EXPECT_TRUE(fs::is_directory(store().folder(info.id)));
#ifndef _WIN32
        if (info.kind != Kind::Main) {
            EXPECT_EQ(fs::status(store().folder(info.id)).permissions(), fs::perms::owner_all);
        }
#endif
    }
    EXPECT_EQ(folders.size(), 4u);
    Info again;
    ASSERT_EQ(store().guest(again), Status::Ok);
    EXPECT_EQ(again.id, guest.id);   // one Guest
    EXPECT_FALSE(home.id == work.id);
}

TEST_F(LocalAccounts, TheProfileFolderFollowsTheAccount) {
    Info local = makeLocal("Home");
    UserData::setProfileDir(store().folder(local.id));
    EXPECT_EQ(UserData::profileDir(), store().folder(local.id));
    EXPECT_NE(UserData::baseProfileDir(), UserData::profileDir());
    UserData::setProfileDir("");
    EXPECT_EQ(UserData::profileDir(), UserData::baseProfileDir());
}

TEST_F(LocalAccounts, NamesAreCutBetweenCharacters) {
    std::string longName;
    for (int i = 0; i < 60; ++i) longName += "\xC3\xA9";
    EXPECT_EQ(cleanName(longName).size(), 80u);
    EXPECT_EQ(cleanName(" \n\t "), "");
    EXPECT_EQ(makeLocal("").name, "Local account");
}

TEST_F(LocalAccounts, RemembersTheLastOneUnlessItIsGone) {
    Info local = makeLocal("Home");
    store().setLastUsed(local.id);
    EXPECT_EQ(store().lastUsed(), local.id);
    ASSERT_TRUE(store().erase(local.id));
    EXPECT_EQ(store().lastUsed(), "main");
    std::ofstream(base / "last-account") << "../../etc\n";
    EXPECT_EQ(store().lastUsed(), "main");
}

TEST_F(LocalAccounts, PassphraseOrRecoveryKeyOpensIt) {
    Info info = makeLocal("Home");
    EXPECT_EQ(open(info, kPass), Status::Ok);
    EXPECT_EQ(open(info, recovery), Status::Ok);
    EXPECT_EQ(open(info, "correct horse batterx"), Status::WrongSecret);
    EXPECT_EQ(open(info, ""), Status::WrongSecret);
    EXPECT_TRUE(keys.keys.empty());   // a passphrase needs nothing of this device
}

TEST_F(LocalAccounts, PinNeedsTheKeyStore) {
    Info info = makeLocal("Home", UnlockKind::Pin, "482915");
    EXPECT_EQ(keys.keys.size(), 1u);
    EXPECT_EQ(open(info, "482915"), Status::Ok);
    EXPECT_EQ(open(info, "482916"), Status::WrongSecret);
    keys.answers = false;
    EXPECT_EQ(open(info, "482915"), Status::IoError);   // not "wrong PIN"
    EXPECT_EQ(open(info, recovery), Status::Ok);
    keys.present = false;
    EXPECT_FALSE(store().canUsePin());
    EXPECT_EQ(open(info, "482915"), Status::IoError);
    keys = {};   // the user's key store was reset
    EXPECT_EQ(open(info, "482915"), Status::IoError);
    EXPECT_TRUE(keys.keys.empty());
}

TEST_F(LocalAccounts, AFailedCreationLeavesNothing) {
    Info info;
    EXPECT_EQ(store().createLocal("x", UnlockKind::Pin, "12345", info, recovery), Status::WeakSecret);
    EXPECT_EQ(store().createLocal("x", UnlockKind::Passphrase, "short", info, recovery), Status::WeakSecret);
    keys.present = false;
    EXPECT_EQ(store().createLocal("x", UnlockKind::Pin, "482915", info, recovery), Status::IoError);
    EXPECT_EQ(store().all().size(), 1u);
    EXPECT_TRUE(!fs::exists(base / "accounts") || fs::is_empty(base / "accounts"));
    EXPECT_TRUE(recovery.empty());
}

TEST_F(LocalAccounts, HalfMadeAndForeignFoldersAreNotAccounts) {
    fs::create_directories(base / "accounts" / "0123456789abcdef");
    fs::create_directories(base / "accounts" / "not-an-id");
    std::ofstream(base / "accounts" / "not-an-id" / "account-info.tsv") << "local\tX\n";
    fs::create_directories(base / "accounts" / "0123456789abcdee");
    std::ofstream(base / "accounts" / "0123456789abcdee" / "account-info.tsv") << "future\tX\n";
    EXPECT_EQ(store().all().size(), 1u);
}

TEST_F(LocalAccounts, GuestOpensWithoutASecretAndKeepsItsPasswords) {
    Info guest;
    ASSERT_EQ(store().guest(guest), Status::Ok);
    bool secure = false;
    {
        Vault::PasswordVault vault(store().vaultPath(guest.id), 14);
        ASSERT_EQ(store().openGuest(guest.id, vault, secure), Status::Ok);
        EXPECT_TRUE(secure);
        ASSERT_EQ(vault.save("https://example.com", "a", "secret"), Status::Ok);
    }
    Vault::PasswordVault vault(store().vaultPath(guest.id), 14);
    ASSERT_EQ(store().openGuest(guest.id, vault, secure), Status::Ok);
    EXPECT_EQ(vault.entries().size(), 1u);
    // Without its key it is an error, and the vault stays as it is
    keys.present = false;
    Vault::PasswordVault again(store().vaultPath(guest.id), 14);
    EXPECT_EQ(store().openGuest(guest.id, again, secure), Status::IoError);
    keys.present = true;
    EXPECT_EQ(store().openGuest(guest.id, again, secure), Status::Ok);
}

TEST_F(LocalAccounts, GuestWithoutAKeyStoreSaysSo) {
    keys.present = false;
    Info guest;
    ASSERT_EQ(store().guest(guest), Status::Ok);
    bool secure = true;
    Vault::PasswordVault vault(store().vaultPath(guest.id), 14);
    ASSERT_EQ(store().openGuest(guest.id, vault, secure), Status::Ok);
    EXPECT_FALSE(secure);
    keys.present = true;   // a key store installed later does not shut it out
    Vault::PasswordVault again(store().vaultPath(guest.id), 14);
    EXPECT_EQ(store().openGuest(guest.id, again, secure), Status::Ok);
    EXPECT_FALSE(secure);
}

TEST_F(LocalAccounts, ErasingDeletesThatAccountOnly) {
    Info home = makeLocal("Home", UnlockKind::Pin, "482915"), work = makeLocal("Work", UnlockKind::Pin, "482915");
    EXPECT_EQ(keys.keys.size(), 2u);
    ASSERT_TRUE(store().erase(home.id));
    EXPECT_FALSE(fs::exists(store().folder(home.id)));
    EXPECT_EQ(keys.keys.size(), 1u);
    EXPECT_EQ(open(work, "482915"), Status::Ok);
    EXPECT_TRUE(fs::exists(base / "history.tsv"));
    for (const char* no : {"main", "", ".", "..", "../accounts", "0123456789abcdef", "0123456789ABCDEF"}) {
        EXPECT_FALSE(store().erase(no)) << no;
    }
    EXPECT_TRUE(fs::exists(base / "history.tsv"));
    EXPECT_EQ(store().all().size(), 2u);
}

#ifndef _WIN32
TEST_F(LocalAccounts, ErasingDoesNotFollowLinks) {
    fs::path outside = base / "outside";
    fs::create_directories(outside);
    std::ofstream(outside / "keep") << "x";
    Info home = makeLocal("Home");
    fs::create_directory_symlink(outside, fs::path(store().folder(home.id)) / "link");
    ASSERT_TRUE(store().erase(home.id));
    EXPECT_TRUE(fs::exists(outside / "keep"));
    fs::create_directory_symlink(outside, base / "accounts" / "0123456789abcdef");
    EXPECT_FALSE(store().erase("0123456789abcdef"));
    EXPECT_TRUE(fs::exists(outside / "keep"));
}
#endif

TEST_F(LocalAccounts, AnOpenAccountIsErasedOnlyAfterItCloses) {
    Info guest;
    ASSERT_EQ(store().guest(guest), Status::Ok);
    EXPECT_FALSE(store().inUse(guest.id));
    {
        InUse one(store().folder(guest.id), false), two(store().folder(guest.id), false);
        EXPECT_TRUE(one.held());
        EXPECT_TRUE(two.held());
        EXPECT_TRUE(store().inUse(guest.id));
        EXPECT_FALSE(store().erase(guest.id));
        EXPECT_TRUE(store().find(guest.id).has_value());
        ASSERT_TRUE(store().requestErase(guest.id));
        store().eraseRequested();
        EXPECT_TRUE(fs::exists(store().folder(guest.id)));
        EXPECT_FALSE(store().find(guest.id).has_value());   // but it opens no more
    }
    store().eraseRequested();
    EXPECT_FALSE(fs::exists(store().folder(guest.id)));
    Info fresh;
    ASSERT_EQ(store().guest(fresh), Status::Ok);
    EXPECT_NE(fresh.id, guest.id);
    EXPECT_FALSE(store().requestErase("main"));
}

TEST_F(LocalAccounts, SessionLocksAndOpens) {
    Info info = makeLocal("Home");
    Session session(store(), info);
    EXPECT_TRUE(session.locked());
    EXPECT_EQ(session.vault(), nullptr);
    session.unlock("wrong wrong wrong");
    EXPECT_EQ(finish(session), Status::WrongSecret);
    EXPECT_TRUE(session.locked());
    EXPECT_FALSE(session.everOpened());
    session.unlock(kPass);
    EXPECT_EQ(finish(session), Status::Ok);
    EXPECT_FALSE(session.locked());
    ASSERT_NE(session.vault(), nullptr);
    session.lock();
    EXPECT_TRUE(session.locked());
    EXPECT_TRUE(session.everOpened());
    EXPECT_EQ(session.vault(), nullptr);
    // Locked while the work runs: it must not open afterwards
    session.unlock(kPass);
    session.lock();
    finish(session);
    EXPECT_TRUE(session.locked());
    EXPECT_EQ(session.vault(), nullptr);
}

TEST_F(LocalAccounts, ChangingTheSecretNeedsTheCurrentOne) {
    Info info = makeLocal("Home");
    Session session(store(), info);
    session.changeSecret(kPass, UnlockKind::Pin, "482915");   // locked: nothing happens
    EXPECT_EQ(session.phase(), Session::Phase::Locked);
    session.unlock(kPass);
    ASSERT_EQ(finish(session), Status::Ok);
    session.changeSecret("not the passphrase", UnlockKind::Pin, "482915");
    EXPECT_EQ(finish(session), Status::WrongSecret);
    EXPECT_FALSE(session.locked());
    EXPECT_EQ(open(info, kPass), Status::Ok);

    session.changeSecret(kPass, UnlockKind::Pin, "482915");
    EXPECT_EQ(finish(session), Status::Ok);
    EXPECT_EQ(open(info, kPass), Status::WrongSecret);
    EXPECT_EQ(open(info, "482915"), Status::Ok);
    EXPECT_EQ(open(info, recovery), Status::Ok);

    // A forgotten PIN: the recovery key stands in for it
    session.changeSecret(recovery, UnlockKind::Passphrase, "a brand new phrase");
    EXPECT_EQ(finish(session), Status::Ok);
    EXPECT_EQ(open(info, "482915"), Status::WrongSecret);
    EXPECT_EQ(open(info, "a brand new phrase"), Status::Ok);

    session.newRecoveryKey("a brand new phrase");
    EXPECT_EQ(finish(session), Status::Ok);
    std::string fresh = session.takeRecoveryKey();
    EXPECT_TRUE(session.takeRecoveryKey().empty());
    EXPECT_EQ(open(info, fresh), Status::Ok);
    EXPECT_EQ(open(info, recovery), Status::WrongSecret);
}

TEST(LocalAccountArguments, AccountAndPage) {
    char program[] = "zepra", account[] = "--account=main", page[] = "https://example.com";
    char* both[] = {program, account, page};
    EXPECT_EQ(accountArgument(3, both), "main");
    EXPECT_STREQ(pageArgument(3, both), "https://example.com");
    EXPECT_EQ(accountArgument(1, both), "");
    EXPECT_EQ(pageArgument(2, both), nullptr);
}
