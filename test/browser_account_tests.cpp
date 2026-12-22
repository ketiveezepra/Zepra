// Tests for the Ketivee account: the sign-in protocol and the saved sign-in,
// against a fake account service.
#include <gtest/gtest.h>

#include "account.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;
using namespace ZepraBrowser::Account;

namespace {

std::string field(const std::string& form, const std::string& name) {
    return [&] {
        std::istringstream in(form);
        std::string f;
        while (std::getline(in, f, '&')) {
            if (f.rfind(name + "=", 0) == 0) return f.substr(name.size() + 1);
        }
        return std::string();
    }();
}

std::string query(const std::string& url, const std::string& name) { return field(url.substr(url.find('?') + 1), name); }

/// Issues code "good" and one refresh token at a time, as the real one does
struct FakeService {
    std::mutex mutex;
    std::condition_variable changed;
    std::string challenge;          // of the authorize request
    std::string refresh;            // the one that works now
    int issued = 0, revoked = 0, tokenRequests = 0;
    bool offline = false;
    bool holdToken = false;         // token answers wait until this is false

    Response answer(const std::string& url, const std::string& form, const std::string& bearer) {
        std::unique_lock<std::mutex> lock(mutex);
        if (offline) return {0, "", "no route"};
        if (url == "https://id.test/api/oauth/token") {
            ++tokenRequests;
            changed.notify_all();
            changed.wait(lock, [&] { return !holdToken; });
            bool ok = field(form, "client_id") == "zepra-browser" && form.find("client_secret") == std::string::npos;
            if (field(form, "grant_type") == "authorization_code") {
                ok = ok && field(form, "code") == "good" && codeChallenge(field(form, "code_verifier")) == challenge;
            } else {
                ok = ok && !refresh.empty() && field(form, "refresh_token") == refresh;
            }
            if (!ok) return {400, R"({"error":"invalid_grant"})", ""};
            refresh = "refresh" + std::to_string(++issued);
            return {200, R"({"access_token":"access","refresh_token":")" + refresh + "\"}", ""};
        }
        if (url == "https://id.test/api/oauth/userinfo" && bearer == "access") {
            return {200, R"({"sub":"u1","name":"Asha Rao","email":"asha@example.com"})", ""};
        }
        if (url == "https://id.test/api/oauth/revoke") {
            if (field(form, "token") == refresh) refresh.clear();
            ++revoked;
            return {200, "{}", ""};
        }
        return {404, "", ""};
    }
};

class AccountTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir = fs::temp_directory_path() / (std::string("zepra_account_") + info->name() + "_" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string file() const { return (dir / "account.ini").string(); }
    Account make() {
        return Account("https://id.test", file(), [this](const std::string& u, const std::string& f, const std::string& b) {
            return service.answer(u, f, b);
        });
    }
    /// Starts a sign-in and returns the callback the service would send
    std::string start(Account& account, bool signUp = false) {
        std::string url = account.begin(signUp);
        std::lock_guard<std::mutex> lock(service.mutex);
        service.challenge = query(url, "code_challenge");
        return "zepra://auth/callback?code=good&state=" + query(url, "state");
    }
    void signIn(Account& account) {
        ASSERT_TRUE(account.handleCallback(start(account)));
        account.wait();
        ASSERT_EQ(account.state().phase, Phase::SignedIn);
    }

    fs::path dir;
    FakeService service;
};

constexpr std::time_t kTwoDays = 2 * 24 * 60 * 60;

}  // namespace

TEST(AccountProtocol, ChallengeMatchesTheRfcExample) {   // RFC 7636 appendix B
    EXPECT_EQ(codeChallenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"), "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

TEST(AccountProtocol, CallbackAddress) {
    EXPECT_TRUE(isCallbackUrl("zepra://auth/callback"));
    EXPECT_TRUE(isCallbackUrl("zepra://auth/callback?code=a"));
    EXPECT_FALSE(isCallbackUrl("zepra://auth/callbackother?code=a"));
    EXPECT_FALSE(isCallbackUrl("https://x.test/?u=zepra://auth/callback"));
    Callback c = parseCallback("zepra://auth/callback?code=a%2Fb+c&state=s%3D1&error=no#x");
    EXPECT_EQ(c.code, "a/b c");
    EXPECT_EQ(c.state, "s=1");
    EXPECT_EQ(c.error, "no");
}

TEST(AccountProtocol, OnlyASafeServerIsUsed) {
    EXPECT_EQ(serverUrl(""), kDefaultServer);
    EXPECT_EQ(serverUrl("https://id.test/"), "https://id.test");
    EXPECT_EQ(serverUrl("http://localhost:7951"), "http://localhost:7951");
    EXPECT_EQ(serverUrl("http://id.test"), kDefaultServer);
    EXPECT_EQ(serverUrl("http://localhost.evil.test"), kDefaultServer);
    EXPECT_EQ(serverUrl("http://localhost:1@evil.test"), kDefaultServer);
}

TEST_F(AccountTest, SignUpOpensTheSignUpPage) {
    Account account = make();
    std::string signUp = account.begin(true), signIn = account.begin(false);
    EXPECT_EQ(signUp.rfind("https://id.test/api/oauth/authorize?", 0), 0u);
    EXPECT_EQ(query(signUp, "prompt"), "create");
    EXPECT_EQ(query(signIn, "prompt"), "");
    EXPECT_EQ(query(signIn, "code_challenge_method"), "S256");
    EXPECT_EQ(query(signIn, "redirect_uri"), "zepra%3A%2F%2Fauth%2Fcallback");
    EXPECT_NE(query(signUp, "state"), query(signIn, "state"));
    EXPECT_EQ(account.state().phase, Phase::WaitingForBrowser);
}

TEST_F(AccountTest, SignsInAndStaysSignedIn) {
    {
        Account account = make();
        signIn(account);
        EXPECT_EQ(account.state().profile.name, "Asha Rao");
        EXPECT_EQ(account.state().profile.email, "asha@example.com");
    }
#ifndef _WIN32
    EXPECT_EQ(fs::status(file()).permissions() & fs::perms::all, fs::perms::owner_read | fs::perms::owner_write);
#endif
    Account next = make();
    next.load();
    EXPECT_EQ(next.state().phase, Phase::SignedIn);
    EXPECT_EQ(next.state().profile.email, "asha@example.com");
    next.wait();
    EXPECT_EQ(service.tokenRequests, 1);   // still fresh: nothing to renew
}

TEST_F(AccountTest, IgnoresCallbacksItDidNotAskFor) {
    Account account = make();
    EXPECT_FALSE(account.handleCallback("zepra://auth/callback?code=good&state="));
    EXPECT_FALSE(account.handleCallback("zepra://auth/callback?code=good"));
    std::string callback = start(account);
    EXPECT_FALSE(account.handleCallback("zepra://auth/callback?code=attacker&state=guess"));
    EXPECT_EQ(account.state().phase, Phase::WaitingForBrowser);   // the real one still works
    EXPECT_TRUE(account.handleCallback(callback));
    EXPECT_FALSE(account.handleCallback(callback));   // once
    account.wait();
    EXPECT_EQ(service.tokenRequests, 1);
}

TEST_F(AccountTest, ReportsARefusedSignIn) {
    Account account = make();
    std::string state = query(account.begin(false), "state");
    EXPECT_TRUE(account.handleCallback("zepra://auth/callback?error=access_denied&state=" + state));
    EXPECT_EQ(account.state().phase, Phase::SignedOut);
    EXPECT_EQ(account.state().error, "The sign-in was cancelled.");

    std::string callback = start(account);
    service.offline = true;
    EXPECT_TRUE(account.handleCallback(callback));
    account.wait();
    EXPECT_EQ(account.state().phase, Phase::SignedOut);
    EXPECT_NE(account.state().error, "");
    EXPECT_FALSE(fs::exists(file()));
}

TEST_F(AccountTest, RenewsAnOldSignIn) {
    { Account account = make(); signIn(account); }
    { Account account = make(); account.load(std::time(nullptr) + kTwoDays); account.wait(); }
    EXPECT_EQ(service.refresh, "refresh2");
    // The renewed token was saved: the first one no longer works
    Account account = make();
    account.load(std::time(nullptr) + kTwoDays);
    account.wait();
    EXPECT_EQ(account.state().phase, Phase::SignedIn);
    EXPECT_EQ(service.refresh, "refresh3");
}

TEST_F(AccountTest, StaysSignedInOfflineButNotWhenRefused) {
    { Account account = make(); signIn(account); }
    service.offline = true;
    {
        Account account = make();
        account.load(std::time(nullptr) + kTwoDays);
        account.wait();
        EXPECT_EQ(account.state().phase, Phase::SignedIn);
    }
    service.offline = false;
    service.refresh = "";
    Account account = make();
    account.load(std::time(nullptr) + kTwoDays);
    account.wait();
    EXPECT_EQ(account.state().phase, Phase::SignedOut);
    EXPECT_NE(account.state().error, "");
    EXPECT_FALSE(fs::exists(file()));
}

TEST_F(AccountTest, SignOutForgetsAndRevokes) {
    Account account = make();
    signIn(account);
    account.signOut();
    EXPECT_EQ(account.state().phase, Phase::SignedOut);
    EXPECT_EQ(account.state().profile.email, "");
    EXPECT_FALSE(fs::exists(file()));
    account.wait();
    EXPECT_EQ(service.refresh, "");
}

TEST_F(AccountTest, CancelWhileSigningInLeavesNothingBehind) {
    Account account = make();
    std::string callback = start(account);
    { std::lock_guard<std::mutex> lock(service.mutex); service.holdToken = true; }
    ASSERT_TRUE(account.handleCallback(callback));
    {
        std::unique_lock<std::mutex> lock(service.mutex);
        service.changed.wait(lock, [&] { return service.tokenRequests == 1; });
    }
    account.cancel();
    { std::lock_guard<std::mutex> lock(service.mutex); service.holdToken = false; }
    service.changed.notify_all();
    account.wait();
    EXPECT_EQ(account.state().phase, Phase::SignedOut);
    EXPECT_FALSE(fs::exists(file()));
    EXPECT_EQ(service.refresh, "");   // the token that arrived too late was revoked
}
