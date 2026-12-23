// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "account.hpp"
#include "user_data.hpp"

#include "nxjson.h"

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace ZepraBrowser::Account {

namespace {

constexpr std::time_t kRenewAfter = 24 * 60 * 60;

std::string formEncode(std::initializer_list<std::pair<const char*, std::string>> fields) {
    std::string out;
    for (const auto& [name, value] : fields) {
        if (!out.empty()) out += '&';
        out += std::string(name) + "=" + UserData::percentEncode(value);
    }
    return out;
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string formDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out += ' ';
        } else if (s[i] == '%' && i + 2 < s.size() && hexValue(s[i + 1]) >= 0 && hexValue(s[i + 2]) >= 0) {
            out += (char)(hexValue(s[i + 1]) * 16 + hexValue(s[i + 2]));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

/// 32 random bytes as text, or "" when the system has no randomness to give
std::string randomToken() {
    unsigned char bytes[32];
    if (RAND_bytes(bytes, sizeof bytes) != 1) return "";
    return base64Url(bytes, sizeof bytes);
}

bool sameSecret(const std::string& a, const std::string& b) {
    return !a.empty() && a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

using Json = std::unique_ptr<NxJsonValue, void (*)(NxJsonValue*)>;

Json parseJson(const std::string& text) {
    NxJsonParseError error{};
    return Json(nx_json_parse_len(text.data(), text.size(), &error), nx_json_free);
}

std::string jsonString(const Json& object, const char* key) {
    if (!object || !nx_json_is_object(object.get())) return "";
    const NxJsonValue* v = nx_json_object_get(object.get(), key);
    if (!v || !nx_json_is_string(v)) return "";
    return std::string(nx_json_get_string(v), nx_json_get_string_len(v));
}

struct Saved {
    std::string server;         // the token belongs to this service only
    std::string refreshToken;
    Profile profile;
    std::time_t renewed = 0;
};

Saved readSaved(const std::string& path) {
    Saved s;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), value = UserData::unescapeField(line.substr(eq + 1));
        if (key == "server") s.server = value;
        else if (key == "refresh_token") s.refreshToken = value;
        else if (key == "id") s.profile.id = value;
        else if (key == "name") s.profile.name = value;
        else if (key == "email") s.profile.email = value;
        else if (key == "renewed") s.renewed = (std::time_t)std::strtoll(value.c_str(), nullptr, 10);
    }
    return s;
}

/// Writes the file so that only the user can read it: the permissions are set
/// while it is still empty
bool writeSaved(const std::string& path, const Saved& s) {
    std::error_code ec;
    fs::path target(path);
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    std::string temp = path + ".tmp";
    fs::remove(temp, ec);
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        fs::permissions(temp, fs::perms::owner_read | fs::perms::owner_write, ec);
        if (ec) return false;
        auto line = [&](const char* key, const std::string& value) {
            out << key << '=' << UserData::escapeField(value) << '\n';
        };
        line("server", s.server);
        line("refresh_token", s.refreshToken);
        line("id", s.profile.id);
        line("name", s.profile.name);
        line("email", s.profile.email);
        line("renewed", std::to_string((long long)s.renewed));
        if (!out.flush()) return false;
    }
    fs::rename(temp, target, ec);
    if (ec) fs::remove(temp, ec);
    return !ec;
}

std::string describeFailure(const Response& r) {
    if (r.status == 0) return "Could not reach the Ketivee account service. Check your connection and try again.";
    return "The Ketivee account service refused the sign-in (" + std::to_string(r.status) + "). Please try again.";
}

}  // namespace

// ---------------------------------------------------------------------------
// Protocol
// ---------------------------------------------------------------------------

std::string base64Url(const unsigned char* data, size_t size) {
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    unsigned bits = 0;
    int count = 0;
    for (size_t i = 0; i < size; ++i) {
        bits = (bits << 8) | data[i];
        count += 8;
        while (count >= 6) {
            count -= 6;
            out += digits[(bits >> count) & 63];
        }
    }
    if (count > 0) out += digits[(bits << (6 - count)) & 63];
    return out;
}

std::string codeChallenge(const std::string& verifier) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), digest);
    return base64Url(digest, sizeof digest);
}

bool isCallbackUrl(const std::string& url) {
    static const std::string base = kCallbackUrl;
    return url.compare(0, base.size(), base) == 0 &&
           (url.size() == base.size() || url[base.size()] == '?' || url[base.size()] == '#');
}

Callback parseCallback(const std::string& url) {
    Callback out;
    size_t start = url.find('?');
    if (start == std::string::npos) return out;
    std::istringstream query(url.substr(start + 1, url.find('#', start) - start - 1));
    std::string field;
    while (std::getline(query, field, '&')) {
        size_t eq = field.find('=');
        if (eq == std::string::npos) continue;
        std::string name = field.substr(0, eq), value = formDecode(field.substr(eq + 1));
        if (name == "code") out.code = value;
        else if (name == "state") out.state = value;
        else if (name == "error") out.error = value;
    }
    return out;
}

std::string serverUrl(const std::string& configured) {
    std::string url = configured;
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.rfind("https://", 0) == 0 && url.size() > 8) return url;
    if (url.rfind("http://", 0) == 0) {
        // Exactly this machine: "localhost.example.com" and "localhost@evil" are not
        std::string host = url.substr(7, url.find_first_of(":/?#@", 7) - 7);
        if ((host == "localhost" || host == "127.0.0.1") && url.find('@') == std::string::npos) return url;
    }
    if (!url.empty()) std::cerr << "[Account] ignored an account server that is not https" << std::endl;
    return kDefaultServer;
}

// ---------------------------------------------------------------------------
// Account
// ---------------------------------------------------------------------------

struct Account::Shared {
    const std::string server;
    const std::string path;
    const Sender send;

    mutable std::mutex mutex;
    mutable std::condition_variable idle;
    State state;
    std::string refreshToken;
    // The sign-in under way
    std::string verifier;
    std::string expectedState;
    // Changes with every begin, callback, cancel and sign-out: an answer that
    // arrives after one of them is dropped
    unsigned generation = 0;
    int running = 0;

    Shared(std::string server_, std::string path_, Sender send_)
        : server(std::move(server_)), path(std::move(path_)), send(std::move(send_)) {}

    void forgetAttempt() {
        verifier.clear();
        expectedState.clear();
        ++generation;
    }

    void forgetAccount() {
        state.phase = Phase::SignedOut;
        state.profile = {};
        refreshToken.clear();
        std::error_code ec;
        fs::remove(path, ec);
    }

    /// Runs work on its own thread; the thread keeps `self` alive (lock held)
    static void run(const std::shared_ptr<Shared>& self, std::function<void(Shared&)> work) {
        ++self->running;
        std::thread([self, work = std::move(work)]() {
            work(*self);
            std::lock_guard<std::mutex> lock(self->mutex);
            --self->running;
            self->idle.notify_all();
        }).detach();
    }

    void revoke(const std::string& token) {
        send(server + "/api/oauth/revoke", formEncode({{"token", token}, {"client_id", kClientId}}), "");
    }

    /// Exchanges a code or a refresh token, then asks who the user is.
    /// Not called with the lock held.
    void requestTokens(const std::string& form, unsigned forGeneration, bool renewing) {
        Response answer = send(server + "/api/oauth/token", form, "");
        Json tokens = parseJson(answer.body);
        std::string access = jsonString(tokens, "access_token"), refresh = jsonString(tokens, "refresh_token");
        if (answer.status != 200 || access.empty() || refresh.empty()) {
            std::lock_guard<std::mutex> lock(mutex);
            if (generation != forGeneration) return;
            // A renewal that could not be made (offline, service down) changes
            // nothing; only the service saying the sign-in is over ends it
            if (renewing && jsonString(tokens, "error") != "invalid_grant") return;
            std::cerr << "[Account] " << (renewing ? "sign-in expired" : "sign-in failed") << ": status "
                      << answer.status << std::endl;
            forgetAccount();
            state.error = renewing ? "You were signed out. Please sign in again." : describeFailure(answer);
            return;
        }

        if (renewing) {
            // The old refresh token no longer works: keep the new one before anything else
            std::lock_guard<std::mutex> lock(mutex);
            if (generation == forGeneration) {
                refreshToken = refresh;
                save();
            }
        }

        Response who = send(server + "/api/oauth/userinfo", "", access);
        Json info = parseJson(who.body);
        Profile profile{jsonString(info, "sub"), jsonString(info, "name"), jsonString(info, "email")};
        if (profile.name.empty()) profile.name = jsonString(info, "given_name");
        const bool known = who.status == 200 && !profile.id.empty();

        std::unique_lock<std::mutex> lock(mutex);
        if (generation != forGeneration) {
            // Cancelled or signed out meanwhile: this sign-in must not live on
            lock.unlock();
            revoke(refresh);
            return;
        }
        if (!known) {
            if (renewing) return;   // still signed in, with the profile known so far
            forgetAccount();
            state.error = describeFailure(who);
            lock.unlock();
            revoke(refresh);
            return;
        }
        refreshToken = refresh;
        state = {Phase::SignedIn, profile, ""};
        save();
    }

    void save() const {   // lock held
        if (!writeSaved(path, {server, refreshToken, state.profile, std::time(nullptr)})) {
            std::cerr << "[Account] could not save " << path << std::endl;
        }
    }
};

Account::Account(std::string server, std::string path, Sender sender)
    : shared_(std::make_shared<Shared>(std::move(server), std::move(path), std::move(sender))) {}

void Account::load(std::time_t now) {
    Saved saved = readSaved(shared_->path);
    if (saved.refreshToken.empty() || saved.server != shared_->server) return;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->refreshToken = saved.refreshToken;
    shared_->state = {Phase::SignedIn, saved.profile, ""};
    if (now - saved.renewed < kRenewAfter && now >= saved.renewed) return;
    std::string form = formEncode({{"grant_type", "refresh_token"}, {"client_id", kClientId},
                                   {"refresh_token", saved.refreshToken}});
    Shared::run(shared_, [form, generation = shared_->generation](Shared& s) { s.requestTokens(form, generation, true); });
}

std::string Account::begin(bool signUp) {
    std::string verifier = randomToken(), state = randomToken();
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (shared_->state.phase == Phase::SignedIn) return "";
    shared_->forgetAttempt();
    if (verifier.empty() || state.empty()) {
        shared_->state = {Phase::SignedOut, {}, "The system could not create a secure sign-in. Please try again."};
        return "";
    }
    shared_->verifier = verifier;
    shared_->expectedState = state;
    shared_->state = {Phase::WaitingForBrowser, {}, ""};
    std::string url = shared_->server + "/api/oauth/authorize?" +
                      formEncode({{"response_type", "code"}, {"client_id", kClientId},
                                  {"redirect_uri", kCallbackUrl}, {"scope", "openid profile email offline_access"},
                                  {"state", state}, {"code_challenge", codeChallenge(verifier)},
                                  {"code_challenge_method", "S256"}});
    if (signUp) url += "&prompt=create";
    return url;
}

bool Account::handleCallback(const std::string& url) {
    if (!isCallbackUrl(url)) return false;
    Callback answer = parseCallback(url);
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (!sameSecret(answer.state, shared_->expectedState)) {
        std::cerr << "[Account] ignored a callback that does not answer this browser's sign-in" << std::endl;
        return false;
    }
    std::string verifier = shared_->verifier;
    shared_->forgetAttempt();   // one answer per attempt
    if (!answer.error.empty() || answer.code.empty()) {
        shared_->state = {Phase::SignedOut, {}, answer.error == "access_denied"
                                                    ? "The sign-in was cancelled."
                                                    : "The Ketivee account service could not sign you in. Please try again."};
        return true;
    }
    shared_->state = {Phase::SigningIn, {}, ""};
    std::string form = formEncode({{"grant_type", "authorization_code"}, {"client_id", kClientId},
                                   {"redirect_uri", kCallbackUrl}, {"code", answer.code},
                                   {"code_verifier", verifier}});
    Shared::run(shared_, [form, generation = shared_->generation](Shared& s) { s.requestTokens(form, generation, false); });
    return true;
}

void Account::cancel() {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    if (shared_->state.phase == Phase::SignedIn) return;
    shared_->forgetAttempt();
    shared_->state = {};
}

void Account::signOut() {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    std::string token = shared_->refreshToken;
    shared_->forgetAttempt();
    shared_->forgetAccount();
    shared_->state.error.clear();
    if (!token.empty()) Shared::run(shared_, [token](Shared& s) { s.revoke(token); });
}

State Account::state() const {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return shared_->state;
}

void Account::wait() const {
    std::unique_lock<std::mutex> lock(shared_->mutex);
    shared_->idle.wait(lock, [&] { return shared_->running == 0; });
}

}  // namespace ZepraBrowser::Account
