// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file cookie_broker.hpp
 * @brief The only way page content reaches the cookie jar outside a request
 *
 * document.cookie, and the handshakes of WebSocket and EventSource. Whose
 * cookies they are comes from the document's record (frame_registry.hpp); an
 * unknown or revoked token reads nothing and stores nothing.
 */

#pragma once

#include "broker/frame_registry.hpp"

#include <string>
#include <vector>

namespace Zepra::Networking {
class CookieManager;
}

namespace ZepraBrowser::Broker {

class CookieBroker {
public:
    CookieBroker(const FrameRegistry& frames, Zepra::Networking::CookieManager& jar) : frames_(frames), jar_(jar) {}

    // ---- For the page ----

    /// What document.cookie reads: no HttpOnly cookies. "" for a document
    /// without a site (opaque origin, local file, browser page).
    std::string readForScript(FrameToken token) const;

    /// document.cookie = `text`; false when it was refused
    bool writeFromScript(FrameToken token, const std::string& text);

    // ---- For the browser's own WebSocket and EventSource code ----
    // The answer holds HttpOnly cookies: it goes on the wire, never to the page.

    /// The Cookie header of a handshake with `url` (ws, wss, http or https), ""
    /// for none. `credentials` is the request's mode as in fetch(): omit,
    /// same-origin or include (a WebSocket's always is include).
    std::string headerForHandshake(FrameToken token, const std::string& url, const std::string& credentials) const;

    /// Stores the Set-Cookie headers `url` answered such a handshake with
    void storeFromHandshake(FrameToken token, const std::string& url, const std::string& credentials,
                            const std::vector<std::string>& setCookies);

private:
    const FrameRegistry& frames_;
    Zepra::Networking::CookieManager& jar_;
};

} // namespace ZepraBrowser::Broker
