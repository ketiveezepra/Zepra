// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_services_for_tests.hpp
 * @brief A browser's brokers for tests of pages: the real ones, so that a test
 *        sees the rules and the news of the browser. One object per test; it
 *        must outlive the pages.
 */

#pragma once

#include "broker/frame_registry.hpp"
#include "broker/idb_broker.hpp"
#include "broker/platform_broker.hpp"
#include "broker/storage_broker.hpp"
#include "scripting/script_context.hpp"

#include <map>
#include <string>

namespace ZepraBrowser::Broker {

class TestBrowser {
public:
    FrameRegistry frames;
    StorageBroker storage{frames};
    IdbBroker indexedDb{frames};
    PlatformBroker platform{frames, {[this](const FrameRecord&, FrameToken token) { return acted[token.value()]; },
                                     [this](const std::string& key) { return (uint64_t)storage.localUsage(key).second; },
                                     {}}};
    /// The documents the user just clicked in, by token
    std::map<uint64_t, bool> acted;

    Zepra::WebCore::PageServices servicesOf(FrameToken token) {
        return {storage.hostOf(token), indexedDb.hostOf(token),
                [this, token](Zepra::WebCore::PlatformClient& client, bool worker) {
                    return platform.hostFor(token, client, worker);
                }};
    }

    /// Commits a document at `url` in the tab `tabId` (a new tab when 0) and
    /// gives `page` its services. The page's address is the caller's to set.
    FrameToken commit(Zepra::WebCore::ScriptContext& page, const std::string& url, int tabId = 0, bool opaque = false) {
        const int tab = tabId ? tabId : nextTab_++;
        const FrameToken token = frames.commit(FrameRecord::forDocument(tab, tab, url, opaque, url));
        page.setPageServices(servicesOf(token));
        return token;
    }

    /// The same, for a page that has been initialized, with its address
    FrameToken show(Zepra::WebCore::ScriptContext& page, const std::string& url, int tabId = 0) {
        const FrameToken token = commit(page, url, tabId);
        page.setPageUrl(url);
        return token;
    }

private:
    int nextTab_ = 1000000;
};

} // namespace ZepraBrowser::Broker
