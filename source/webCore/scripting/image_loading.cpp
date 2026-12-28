// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

/**
 * @file image_loading.cpp
 * @brief Images scripts load: img.src set from a script fetches the image
 *        through the page's fetch handler, reads its natural size from the
 *        file's header and fires load or error at the element.
 *
 * The layout loads and decodes the page's images itself (LazyImageLoader);
 * this is the part scripts see: complete, naturalWidth/Height and the
 * events, also for an image that never enters the document, and its pixels
 * when a script draws it to a canvas or makes a texture of it.
 */

#include "scripting/script_context.hpp"
#include "scripting/canvas_bindings.hpp"
#include "scripting/dom_bindings.hpp"
#include "browser/data_url.hpp"
#include "browser/svg_raster.h"
#include "web/paint/image_loader.h"

#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>

// stb_image is compiled into the browser (lazy_image_loader.cpp uses it the same way)
extern "C" {
    unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* channels_in_file, int desired_channels);
    void stbi_image_free(void* retval_from_stbi_load);
}

namespace Zepra::WebCore {

namespace {

uint32_t be16(const unsigned char* p) { return (uint32_t(p[0]) << 8) | p[1]; }
uint32_t be32(const unsigned char* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint32_t le16(const unsigned char* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8); }
uint32_t le24(const unsigned char* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16); }
uint32_t le32(const unsigned char* p) { return le24(p) | (uint32_t(p[3]) << 24); }

/// An SVG's size: its width and height attributes (px), else its viewBox,
/// else 300 x 150
bool svgSize(const std::string& text, int& w, int& h) {
    size_t open = text.find("<svg");
    if (open == std::string::npos) return false;
    size_t close = text.find('>', open);
    const std::string tag = text.substr(open, close == std::string::npos ? std::string::npos : close - open);
    auto attr = [&](const char* name, double& out) {
        std::regex re(std::string(R"(\s)") + name + R"(\s*=\s*["']\s*([0-9.]+)\s*(px)?\s*["'])");
        std::smatch m;
        if (!std::regex_search(tag, m, re)) return false;
        out = std::strtod(m[1].str().c_str(), nullptr);
        return out > 0;
    };
    double width = 0, height = 0;
    bool hasW = attr("width", width), hasH = attr("height", height);
    std::smatch m;
    std::regex viewBox(R"(viewBox\s*=\s*["']\s*[-0-9.]+[\s,]+[-0-9.]+[\s,]+([0-9.]+)[\s,]+([0-9.]+))");
    if ((!hasW || !hasH) && std::regex_search(tag, m, viewBox)) {
        double vw = std::strtod(m[1].str().c_str(), nullptr), vh = std::strtod(m[2].str().c_str(), nullptr);
        if (vw > 0 && vh > 0) {
            if (!hasW && !hasH) { width = vw; height = vh; }
            else if (!hasW) width = height * vw / vh;
            else height = width * vh / vw;
            hasW = hasH = true;
        }
    }
    w = hasW ? int(width + 0.5) : 300;
    h = hasH ? int(height + 0.5) : 150;
    return true;
}

}  // namespace

/// The natural size an image file declares in its header: PNG, GIF, JPEG,
/// WebP, BMP, ICO, AVIF and SVG. False for anything else (not an image)
bool sniffImageSize(const std::string& data, int& width, int& height) {
    const auto* p = reinterpret_cast<const unsigned char*>(data.data());
    const size_t n = data.size();
    width = height = 0;
    if (n >= 24 && std::memcmp(p, "\x89PNG\r\n\x1a\n", 8) == 0) {
        width = int(be32(p + 16)); height = int(be32(p + 20));
    } else if (n >= 10 && (std::memcmp(p, "GIF87a", 6) == 0 || std::memcmp(p, "GIF89a", 6) == 0)) {
        width = int(le16(p + 6)); height = int(le16(p + 8));
    } else if (n >= 4 && p[0] == 0xFF && p[1] == 0xD8) {
        size_t i = 2;
        while (i + 9 < n) {
            if (p[i] != 0xFF) { i++; continue; }
            const unsigned char marker = p[i + 1];
            if (marker == 0xFF) { i++; continue; }
            if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) { i += 2; continue; }
            const uint32_t length = be16(p + i + 2);
            if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                height = int(be16(p + i + 5)); width = int(be16(p + i + 7));
                break;
            }
            if (length < 2) break;
            i += 2 + length;
        }
    } else if (n >= 30 && std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WEBP", 4) == 0) {
        if (std::memcmp(p + 12, "VP8 ", 4) == 0) {
            width = int(le16(p + 26) & 0x3FFF); height = int(le16(p + 28) & 0x3FFF);
        } else if (std::memcmp(p + 12, "VP8L", 4) == 0) {
            const uint32_t bits = le32(p + 21);
            width = int((bits & 0x3FFF) + 1); height = int(((bits >> 14) & 0x3FFF) + 1);
        } else if (std::memcmp(p + 12, "VP8X", 4) == 0) {
            width = int(le24(p + 24) + 1); height = int(le24(p + 27) + 1);
        }
    } else if (n >= 26 && p[0] == 'B' && p[1] == 'M') {
        width = int(le32(p + 18)); height = std::abs(int(le32(p + 22)));
    } else if (n >= 8 && p[0] == 0 && p[1] == 0 && p[2] == 1 && p[3] == 0) {
        width = p[6] ? p[6] : 256; height = p[7] ? p[7] : 256;
    } else if (n >= 12 && std::memcmp(p + 4, "ftyp", 4) == 0) {
        size_t at = data.find("ispe");
        if (at != std::string::npos && at + 16 <= n) {
            width = int(be32(p + at + 8)); height = int(be32(p + at + 12));
        }
    } else {
        const size_t probe = std::min<size_t>(n, 4096);
        const std::string head = data.substr(0, probe);
        if (head.find("<svg") != std::string::npos) return svgSize(data, width, height);
        return false;
    }
    return width > 0 && height > 0;
}

std::shared_ptr<const ImagePixels> decodeImage(const std::string& file) {
    // The header says how much memory it takes: 64 million pixels at most
    constexpr int64_t kMaxPixels = int64_t(1) << 26;
    int width = 0, height = 0;
    if (!sniffImageSize(file, width, height) || int64_t(width) * height > kMaxPixels || file.size() > 0x7FFFFFFF) return nullptr;
    auto out = std::make_shared<ImagePixels>();
    const auto* bytes = reinterpret_cast<const unsigned char*>(file.data());
    if (file.compare(0, 4, "RIFF") == 0) {
        NXRender::DecodedImage image = NXRender::WebPDecoder().decode(bytes, file.size());
        if (!image.valid()) return nullptr;
        out->width = image.width;
        out->height = image.height;
        out->rgba = std::move(image.pixels);
    } else {
        int channels = 0;
        if (unsigned char* pixels = stbi_load_from_memory(bytes, static_cast<int>(file.size()), &out->width, &out->height, &channels, 4)) {
            const size_t size = static_cast<size_t>(out->width) * static_cast<size_t>(out->height) * 4;
            out->rgba.assign(pixels, pixels + size);
            stbi_image_free(pixels);
        } else if (file.find("<svg") != std::string::npos) {
            out->width = width;
            out->height = height;
            if (!ZepraBrowser::SvgRaster::rasterize(file, width, height, {}, out->rgba)) return nullptr;
        }
    }
    if (out->width <= 0 || out->height <= 0 ||
        out->rgba.size() != static_cast<size_t>(out->width) * static_cast<size_t>(out->height) * 4) {
        return nullptr;
    }
    return out;
}

void ScriptContext::startImageLoad(Zepra::Runtime::Object* wrapper, uint64_t request, const std::string& url) {
    if (!wrapper || !domBindings_) return;
    // The element stays alive while its image loads, in or out of the document
    const std::string key = "I" + std::to_string(nextPageFetch_);
    if (callbackStore_) callbackStore_->set(key, Zepra::Runtime::Value::object(wrapper));

    const int id = nextPageFetch_;
    imageLoads_[wrapper] = id;
    auto finish = [this, wrapper, request, key, id](const FetchResponse& response) {
        int width = 0, height = 0;
        const bool ok = response.error.empty() &&
                        (response.status == 0 || (response.status >= 200 && response.status < 300)) &&
                        sniffImageSize(response.body, width, height);
        if (auto it = imageLoads_.find(wrapper); it != imageLoads_.end() && it->second == id) imageLoads_.erase(it);
        // The store keeps the wrapper until its load or error event has run
        const auto answer = [&] {
            domBindings_->imageLoaded(wrapper, request, ok, width, height, response.opaque ? std::string() : response.body);
        };
        if (domBindings_ && answeringImage_) answer();
        else if (domBindings_) runTask(answer, "image load");
        if (callbackStore_) callbackStore_->deleteProperty(key);
        // The window's load event waited for the last of them
        if (loadEventDelayed_ && !answeringImage_ && imageLoads_.empty() && pendingScriptCount() == 0) {
            loadEventDelayed_ = false;
            fireLoadEventNow();
        }
    };

    FetchRequest fetch;
    fetch.url = url;
    fetch.initiator = pageUrl_;
    // An image of another origin loads without its permission, unless the
    // crossorigin attribute asks for it; a page then learns its size only
    fetch.image = true;
    const DOMNode* node = DOMBindings::nodeOf(wrapper);
    const auto* element = node && node->nodeType() == NodeType::Element ? static_cast<const DOMElement*>(node) : nullptr;
    if (!element || !element->hasAttribute("crossorigin")) fetch.mode = "no-cors";
    else if (element->getAttribute("crossorigin") == "use-credentials") fetch.credentials = "include";
    // A data: URL is decoded here and no src fails; both are answered like
    // a load from the network: as a task, never before src= returns
    if (url.empty() || url.compare(0, 5, "data:") == 0) {
        FetchResponse answer;
        std::vector<uint8_t> bytes;
        std::string contentType;
        if (!url.empty() && decodeDataUrl(url, bytes, contentType)) {
            answer.status = 200;
            answer.body.assign(bytes.begin(), bytes.end());
        } else {
            answer.error = url.empty() ? "no src" : "bad data: URL";
        }
        fetchForPage(fetch, finish, &answer);
        return;
    }
    fetchForPage(fetch, finish);
}

bool ScriptContext::awaitImage(Zepra::Runtime::Object* wrapper) {
    auto load = imageLoads_.find(wrapper);
    if (load == imageLoads_.end()) return true;
    const int id = load->second;
    FetchResponse response;
    const auto asked = std::chrono::steady_clock::now();
    const bool here = waitForFetch(id, true, response, imageWaitMs_);
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - asked).count();
    imageWaitMs_ = std::max(0, imageWaitMs_ - static_cast<int>(waited));
    if (!here) return false;
    auto it = pageFetches_.find(id);
    if (it == pageFetches_.end()) return true;
    const auto done = std::move(it->second);
    pageFetches_.erase(it);
    answeringImage_ = true;
    done(response);
    answeringImage_ = false;
    return true;
}

}  // namespace Zepra::WebCore
