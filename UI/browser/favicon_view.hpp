#pragma once

// Site icons on screen: the favicon service (source/integration/favicons.hpp)
// wired to the browser's network and threads, its pixels turned into
// textures, and the letter circle drawn while a site has none. Included once
// into zepra_browser.cpp, after the gfx functions and before browser_panels.hpp.

namespace FI = ZepraBrowser::Favicons;
namespace TF = ZepraBrowser::TextFit;

static std::string documentBaseUrl();

struct FaviconTexture {
    uint32_t id = 0;
    uint64_t version = 0;
    uint64_t lastUse = 0;
};
static std::unordered_map<std::string, FaviconTexture> g_faviconTextures;
static uint64_t g_faviconUseClock = 0;
static constexpr size_t kMaxFaviconTextures = 256;

/// The texture of the host's icon, made (again) when its pixels changed; 0 for none
static uint32_t faviconTexture(const std::string& host) {
    if (host.empty() || isolating()) return 0;   // (sites made them: not decoded here)
    uint64_t version = 0;
    const FI::Image* image = FI::service().lookup(host, &version);
    auto it = g_faviconTextures.find(host);
    if (!image) {
        if (it != g_faviconTextures.end()) {
            if (it->second.id) g_nxGpu.destroyTexture(it->second.id);
            g_faviconTextures.erase(it);
        }
        return 0;
    }
    if (it != g_faviconTextures.end() && it->second.version == version) {
        it->second.lastUse = ++g_faviconUseClock;
        return it->second.id;
    }
    if (it != g_faviconTextures.end()) {
        if (it->second.id) g_nxGpu.destroyTexture(it->second.id);
    } else if (g_faviconTextures.size() >= kMaxFaviconTextures) {
        auto oldest = g_faviconTextures.begin();
        for (auto e = g_faviconTextures.begin(); e != g_faviconTextures.end(); ++e) {
            if (e->second.lastUse < oldest->second.lastUse) oldest = e;
        }
        if (oldest->second.id) g_nxGpu.destroyTexture(oldest->second.id);
        g_faviconTextures.erase(oldest);
    }
    FaviconTexture& t = g_faviconTextures[host];
    t.id = g_nxGpu.createTexture(image->width, image->height, image->rgba.data());
    t.version = version;
    t.lastUse = ++g_faviconUseClock;
    return t.id;
}

/// A coloured circle with the site's first letter (the colour from the host)
static void letterIcon(const std::string& url, float x, float y, float size) {
    std::string host = ZepraBrowser::UserData::hostOf(url);
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    uint32_t h = 0;
    for (char c : host) h = h * 31 + (unsigned char)c;
    static const uint32_t colors[] = {0x8B5CF6, 0xEC4899, 0x3B82F6, 0x10B981, 0xF59E0B, 0xEF4444, 0x14B8A6, 0x6366F1};
    gfx::circle(x + size / 2, y + size / 2, size / 2, colors[h % 8]);
    // The first character, whole (a host may be an IDN shown in Unicode)
    std::string letter = host.empty() ? "#" : host.substr(0, TF::nextBoundary(host, 0));
    if (letter.size() == 1) letter[0] = (char)std::toupper((unsigned char)letter[0]);
    const float fs = std::max(7.0f, size * 0.5f);
    text(letter, x + size / 2 - textWidth(letter, fs) / 2, y + size / 2 + fs * 0.375f, 0xFFFFFF, fs);
}

/// The site's icon when it has one; false (nothing drawn) otherwise
static bool drawFavicon(const std::string& url, float x, float y, float size) {
    uint32_t tex = faviconTexture(FI::hostKey(url));
    if (!tex) return false;
    gfx::texture(x, y, size, size, tex);
    return true;
}

/// The site's icon, or its letter circle
static void drawSiteIcon(const std::string& url, float x, float y, float size) {
    if (!drawFavicon(url, x, y, size)) letterIcon(url, x, y, size);
}

/// The network and threads for the service; icons kept in <profile>/favicons
static void initFavicons() {
    FI::service().configure(
        [](const std::string& url, const std::string& pageUrl, int tabId) {
            FI::FetchResult r;
            if (url.rfind("data:", 0) == 0) {
                std::vector<uint8_t> bytes;
                std::string type;
                if (Zepra::WebCore::decodeDataUrl(url, bytes, type) && bytes.size() <= FI::kMaxIconBytes) {
                    r.ok = true;
                    r.data.assign(bytes.begin(), bytes.end());
                    r.contentType = type;
                }
                return r;
            }
            HttpRequestOptions options;
            options.kind = Zepra::WebCore::ResourceKind::Image;
            options.tabId = tabId;
            options.requester = ZepraBrowser::Broker::Requester::User;   // the browser's, for its tab strip...
            options.initiator = options.pageUrl = pageUrl;                // ...by the page's rules and cookies
            options.headers.push_back({"Accept", "image/png,image/svg+xml,image/x-icon,image/*;q=0.8,*/*;q=0.5"});
            HttpResponse resp = httpRequest(url, options);
            r.ok = resp.success && !resp.blocked && resp.statusCode >= 200 && resp.statusCode < 300;
            if (r.ok) {
                r.data = std::move(resp.data);
                r.contentType = resp.contentType;
            }
            return r;
        },
        [](const std::string& url, std::function<void()> job) {
            fetchPool().post(ZepraBrowser::FetchPool::hostOf(url), ZepraBrowser::FetchPool::Priority::Low, std::move(job));
        },
        ZepraBrowser::UserData::profileDir() + "/favicons");
}

/// The icon links a page may use: an https page never asks for an http icon
/// (it would count as mixed content), and only the network and data: schemes go
static std::vector<FI::IconLink> usableIconLinks(std::vector<FI::IconLink> links, const std::string& pageUrl) {
    const bool secure = pageUrl.rfind("https://", 0) == 0;
    std::vector<FI::IconLink> out;
    for (FI::IconLink& l : links) {
        const std::string scheme = ZepraBrowser::Security::schemeOf(l.href);
        if (scheme == "https" || scheme == "data" || (scheme == "http" && !secure)) out.push_back(std::move(l));
    }
    return out;
}

/// The committed page of the active tab: its <link rel=icon> elements from the DOM
static void faviconsPageCommitted(const Tab& tab) {
    if (tab.showingErrorPage || isolating() || FI::hostKey(tab.url).empty()) return;
    std::vector<FI::IconLink> links;
#ifdef USE_WEBCORE
    if (g_document) {
        const std::string base = documentBaseUrl();
        for (DOMElement* e : g_document->getElementsByTagName("link")) {
            if (!FI::relIsIcon(e->getAttribute("rel"))) continue;
            std::string href = e->getAttribute("href");
            size_t a = href.find_first_not_of(" \t\r\n\f");
            if (a == std::string::npos) continue;
            href = href.substr(a, href.find_last_not_of(" \t\r\n\f") - a + 1);
            links.push_back({resolveUrl(base, href), e->getAttribute("rel"), e->getAttribute("sizes"),
                             e->getAttribute("type")});
            if (links.size() >= 64) break;
        }
    }
#endif
    FI::service().onPageCommitted(tab.url, usableIconLinks(std::move(links), tab.url), tab.id);
}

/// A page that loaded in a background tab: the links read from its HTML
static void faviconsPageParked(const Tab& tab, const std::string& url, const std::string& html,
                               const std::string& mimeType) {
    if (isolating() || FI::hostKey(url).empty()) return;
    std::vector<FI::IconLink> links;
    if (mimeType.empty() || mimeType.find("html") != std::string::npos) {
        for (FI::IconLink& l : FI::scanHtmlForIconLinks(html)) {
            l.href = resolveUrl(url, l.href);
            links.push_back(std::move(l));
        }
    }
    FI::service().onPageCommitted(url, usableIconLinks(std::move(links), url), tab.id);
}

/// The full title of a committed page (entities decoded, whitespace collapsed,
/// invalid UTF-8 replaced): cut only when drawn
static std::string fullPageTitle(const std::string& raw) {
    return TF::cleanDisplayText(TF::decodeBasicEntities(raw));
}

/// A script may set document.title (or its <title> text) at any time: the
/// active tab follows it. Cheap (the head's first <title>), run once a frame.
static void syncActiveTabTitle() {
#ifdef USE_WEBCORE
    Tab* tab = activeTab();
    if (!tab || !g_document || tab->isLoading || tab->showingErrorPage) return;
    std::string title = TF::cleanDisplayText(g_document->title());
    if (title.empty() || title == tab->title) return;
    tab->title = title;
    g_pageTitle = title;
    NXRender::requestFrame();
#endif
}
