// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file remote_page_stub.cpp
 * @brief remote_page.hpp for systems without page processes: none starts, and
 *        each says why
 */

#if !defined(ZEPRA_PAGE_PROCESS)

#include "remote_page.hpp"

#include <cstdlib>
#include <utility>

namespace ZepraBrowser {

namespace PP = Zepra::PageProcess;

struct PageHost::Shared {};

struct RemotePage::State {
    int tabId = 0;
    std::string detail;
    PageLook look;
};

bool siteIsolationAsked() {
    static const bool asked = [] {
        const char* value = std::getenv("ZEPRA_SITE_ISOLATION");
        return value && std::string(value) == "1";
    }();
    return asked;
}

bool pageBodyGrows(uint64_t) { return true; }

RemotePage::RemotePage(std::unique_ptr<State> state) : state_(std::move(state)) {}
RemotePage::~RemotePage() = default;
int RemotePage::tabId() const { return state_->tabId; }
PageFailure RemotePage::failure() const { return PageFailure::Unsupported; }
std::string RemotePage::failureText() const { return "Pages in their own process are not available on this system."; }
const std::string& RemotePage::failureDetail() const { return state_->detail; }
bool RemotePage::commit(RemoteDocument) { return false; }
bool RemotePage::committed() const { return false; }
Broker::FrameToken RemotePage::token() const { return {}; }
void RemotePage::resize(const PP::ResizeView&) {}
void RemotePage::environment(const PP::Environment&) {}
void RemotePage::show(const PP::Visibility&, bool) {}
void RemotePage::input(PP::InputEvent) {}
void RemotePage::edit(PP::EditCommand) {}
void RemotePage::showEntry(const std::string&, std::shared_ptr<const std::string>, bool, float, uint32_t) {}
std::vector<PageNews> RemotePage::takeNews() { return {}; }
const PageLook& RemotePage::look() { return state_->look; }
void RemotePage::adoptPicture(RemotePage&) {}
uint32_t RemotePage::picture(int*, int*) { return 0; }
bool RemotePage::hasPainted() const { return false; }

PageHost::PageHost(PageHostWiring) {}
PageHost::~PageHost() = default;
std::unique_ptr<RemotePage> PageHost::start(int tabId) {
    auto state = std::make_unique<RemotePage::State>();
    state->tabId = tabId;
    return std::unique_ptr<RemotePage>(new RemotePage(std::move(state)));
}
void PageHost::leave(std::unique_ptr<RemotePage>) {}
void PageHost::runMainThreadCalls() {}
void PageHost::setLocked(bool) {}
bool PageHost::mayStartPage(int) { return true; }
void PageHost::forgetTab(int) {}

} // namespace ZepraBrowser

#endif
