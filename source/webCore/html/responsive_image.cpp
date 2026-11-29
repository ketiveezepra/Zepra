// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file responsive_image.cpp
 * @brief srcset, sizes and <picture> source selection (see responsive_image.hpp)
 */

#include "html/responsive_image.hpp"
#include "browser/dom.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace Zepra::WebCore {

namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/// A descriptor's number ("1.5" of "1.5x"); false when it is not a valid one
bool descriptorNumber(const std::string& d, double& out) {
    std::string n = d.substr(0, d.size() - 1);
    if (n.empty()) return false;
    char* end = nullptr;
    out = std::strtod(n.c_str(), &end);
    return end && *end == '\0' && std::isfinite(out);
}

}  // namespace

std::vector<ImageCandidate> parseSrcset(const std::string& s) {
    std::vector<ImageCandidate> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (isSpace(s[i]) || s[i] == ',')) i++;
        if (i >= s.size()) break;
        size_t start = i;
        while (i < s.size() && !isSpace(s[i])) i++;
        std::string url = s.substr(start, i - start);
        std::vector<std::string> descriptors;
        if (!url.empty() && url.back() == ',') {
            while (!url.empty() && url.back() == ',') url.pop_back();
        } else {
            // Descriptors up to the next comma outside parentheses
            std::string current;
            int depth = 0;
            for (; i < s.size(); i++) {
                char c = s[i];
                if (depth == 0 && c == ',') { i++; break; }
                if (depth == 0 && isSpace(c)) {
                    if (!current.empty()) descriptors.push_back(current), current.clear();
                    continue;
                }
                if (c == '(') depth++;
                else if (c == ')' && depth > 0) depth--;
                current += c;
            }
            if (!current.empty()) descriptors.push_back(current);
        }
        if (url.empty()) continue;
        ImageCandidate c;
        c.url = url;
        bool valid = true;
        for (const std::string& raw : descriptors) {
            std::string d = lower(raw);
            double n = 0;
            if (d.back() == 'w' && c.width == 0 && c.density == 0 && descriptorNumber(d, n) && n > 0 &&
                n == std::floor(n)) {
                c.width = n;
            } else if (d.back() == 'x' && c.width == 0 && c.density == 0 && descriptorNumber(d, n) && n >= 0) {
                c.density = n;
            } else if (d.back() == 'h') {
                // A height descriptor (future-compatible); ignored
            } else {
                valid = false;
            }
        }
        if (valid) out.push_back(c);
    }
    return out;
}

std::string chooseImageCandidate(const std::vector<ImageCandidate>& candidates, double sourceSize,
                                 double devicePixelRatio) {
    if (candidates.empty()) return "";
    if (sourceSize <= 0) sourceSize = 1;
    double dpr = devicePixelRatio > 0 ? devicePixelRatio : 1;
    const ImageCandidate* best = nullptr;
    double bestDensity = 0;
    const ImageCandidate* largest = nullptr;
    double largestDensity = -1;
    for (const auto& c : candidates) {
        double density = c.width > 0 ? c.width / sourceSize : (c.density > 0 ? c.density : 1);
        if (density >= dpr - 1e-6 && (!best || density < bestDensity)) {
            best = &c;
            bestDensity = density;
        }
        if (density > largestDensity) {
            largest = &c;
            largestDensity = density;
        }
    }
    return (best ? best : largest)->url;
}

bool imageTypeSupported(const std::string& mimeType) {
    std::string t = lower(mimeType);
    size_t semi = t.find(';');
    if (semi != std::string::npos) t = t.substr(0, semi);
    while (!t.empty() && isSpace(t.back())) t.pop_back();
    while (!t.empty() && isSpace(t.front())) t.erase(t.begin());
    if (t.empty()) return true;
    static const char* supported[] = {"image/jpeg", "image/jpg", "image/pjpeg", "image/png", "image/apng",
                                      "image/gif", "image/webp", "image/svg+xml", "image/bmp",
                                      "image/x-icon", "image/vnd.microsoft.icon"};
    for (const char* s : supported) if (t == s) return true;
    return false;
}

namespace {

std::string selectFrom(const std::string& srcset, const std::string& sizes, const std::string& src,
                       const MediaEnvironment& env) {
    std::vector<ImageCandidate> candidates = parseSrcset(srcset);
    bool hasWidths = std::any_of(candidates.begin(), candidates.end(),
                                 [](const ImageCandidate& c) { return c.width > 0; });
    if (hasWidths) {
        // A srcset with widths: candidates without a "w" are dropped (§4.8.4.3.10)
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                        [](const ImageCandidate& c) { return c.width <= 0; }),
                         candidates.end());
    } else if (!src.empty()) {
        // src is the 1x candidate unless srcset already has one
        bool has1x = std::any_of(candidates.begin(), candidates.end(), [](const ImageCandidate& c) {
            return c.density == 1 || (c.density == 0 && c.width == 0);
        });
        if (!has1x) candidates.push_back(ImageCandidate{src, 0, 1});
    }
    if (candidates.empty()) return src;
    double sourceSize = env.width;
    if (hasWidths) {
        double s = evaluateSourceSizes(sizes, env);
        if (s >= 0) sourceSize = s;
    }
    return chooseImageCandidate(candidates, sourceSize, env.devicePixelRatio);
}

}  // namespace

std::string selectImageSource(const DOMElement* img, const MediaEnvironment& env) {
    if (!img) return "";
    // <picture>: its <source> children before the <img>, the first that matches
    DOMNode* parent = img->parentNode();
    if (parent && parent->nodeType() == NodeType::Element &&
        lower(static_cast<DOMElement*>(parent)->tagName()) == "picture") {
        for (const auto& child : parent->childNodes()) {
            if (child.get() == img) break;
            if (child->nodeType() != NodeType::Element) continue;
            auto* source = static_cast<DOMElement*>(child.get());
            if (lower(source->tagName()) != "source") continue;
            std::string srcset = source->getAttribute("srcset");
            if (srcset.find_first_not_of(" \t\n\r\f") == std::string::npos) continue;
            std::string media = source->getAttribute("media");
            if (media.find_first_not_of(" \t\n\r\f") != std::string::npos && !MediaQueryList::parse(media)->matches(env))
                continue;
            if (source->hasAttribute("type") && !imageTypeSupported(source->getAttribute("type"))) continue;
            std::string chosen = selectFrom(srcset, source->getAttribute("sizes"), "", env);
            if (!chosen.empty()) return chosen;
        }
    }
    return selectFrom(img->getAttribute("srcset"), img->getAttribute("sizes"), img->getAttribute("src"), env);
}

}  // namespace Zepra::WebCore
