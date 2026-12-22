// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// The user's Ketivee account in the browser: sign up, sign in and sign out
// through the Ketivee OAuth service (authorization code with PKCE; the
// browser has no secret). The person types their password only on the
// service's own page, in a normal tab. The service then sends that tab to
// zepra://auth/callback, which the browser handles itself.
//
// Nothing here draws; the browser UI shows state() and calls the actions.
#pragma once

#include <ctime>
#include <functional>
#include <memory>
#include <string>

namespace ZepraBrowser::Account {

inline constexpr const char* kClientId = "zepra-browser";
inline constexpr const char* kCallbackUrl = "zepra://auth/callback";
inline constexpr const char* kDefaultServer = "https://auth.ketivee.com";

struct Response {
    int status = 0;       // 0: no answer (see error)
    std::string body;
    std::string error;
};

/// Sends one request: a GET with `bearer` when form is empty, else a POST of
/// the form (application/x-www-form-urlencoded). Called off the UI thread.
using Sender = std::function<Response(const std::string& url, const std::string& form, const std::string& bearer)>;

struct Profile {
    std::string id;
    std::string name;
    std::string email;
};

enum class Phase { SignedOut, WaitingForBrowser, SigningIn, SignedIn };

struct State {
    Phase phase = Phase::SignedOut;
    Profile profile;
    std::string error;   // why the last sign-in failed, for the user
};

// -- Pieces of the protocol (pure, for tests) ----------------------------------

/// base64url without padding (RFC 4648 section 5)
std::string base64Url(const unsigned char* data, size_t size);
/// The S256 challenge of a PKCE verifier (RFC 7636)
std::string codeChallenge(const std::string& verifier);

/// Whether a URL is the callback address, with any query
bool isCallbackUrl(const std::string& url);

struct Callback {
    std::string code;
    std::string state;
    std::string error;
};
Callback parseCallback(const std::string& url);

/// The service to use: `configured` when it is https (or http on this machine,
/// for development), else the default one. No trailing slash.
std::string serverUrl(const std::string& configured);

// -- The account ---------------------------------------------------------------

class Account {
public:
    /// `path` is the file that keeps the user signed in (readable by the user only)
    Account(std::string server, std::string path, Sender sender);

    /// Reads the saved sign-in; renews it in the background when it is over a day old
    void load(std::time_t now = std::time(nullptr));

    /// Starts a sign-up or sign-in: the page to open in a tab. "" (with
    /// state().error set) when it cannot start.
    std::string begin(bool signUp);

    /// The callback address was reached. False when it does not answer the
    /// sign-in this browser started, and nothing changes then: any web page
    /// can open that address.
    bool handleCallback(const std::string& url);

    /// Forgets a sign-in that was started and not finished
    void cancel();

    /// Signs out here at once, and tells the service in the background
    void signOut();

    State state() const;

    /// Waits for background work (for tests)
    void wait() const;

private:
    struct Shared;
    std::shared_ptr<Shared> shared_;   // background requests may outlive the Account
};

}  // namespace ZepraBrowser::Account
