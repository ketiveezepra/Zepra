// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file frame_policy.cpp
 * @brief X-Frame-Options and Content-Security-Policy for frames (see
 *        frame_policy.hpp)
 */

#include "frame_policy.hpp"
#include "security_policy.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>

namespace ZepraBrowser::FramePolicy {

namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isSpace(s[a])) a++;
    while (b > a && isSpace(s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string lowered(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::vector<std::string> split(const std::string& s, char separator) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t at = s.find(separator, start);
        out.push_back(trimmed(s.substr(start, at == std::string::npos ? std::string::npos : at - start)));
        if (at == std::string::npos) return out;
        start = at + 1;
    }
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && isSpace(s[i])) i++;
        const size_t start = i;
        while (i < s.size() && !isSpace(s[i])) i++;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool endsWith(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

int defaultPort(const std::string& scheme) {
    return scheme == "http" || scheme == "ws" ? 80 : scheme == "https" || scheme == "wss" ? 443 : 0;
}

/// CSP "scheme-part matches": the same, or its secure form
bool schemeMatches(const std::string& wanted, const std::string& scheme) {
    return wanted == scheme || (wanted == "http" && scheme == "https") ||
           (wanted == "ws" && (scheme == "wss" || scheme == "http" || scheme == "https")) ||
           (wanted == "wss" && scheme == "https");
}

/// The path of a URL, percent-decoded enough to compare ("/" at least)
std::string pathOf(const std::string& url) {
    const size_t host = url.find("://");
    if (host == std::string::npos) return "/";
    const size_t start = url.find_first_of("/?#", host + 3);
    if (start == std::string::npos || url[start] != '/') return "/";
    return url.substr(start, url.find_first_of("?#", start) - start);
}

bool hostSourceMatches(const std::string& source, const std::string& url, const Security::Origin& target,
                       const Security::Origin& self, bool redirected) {
    std::string rest = source;
    std::string scheme;
    if (const size_t at = rest.find("://"); at != std::string::npos) {
        scheme = lowered(rest.substr(0, at));
        rest = rest.substr(at + 3);
    }
    std::string path;
    if (const size_t at = rest.find('/'); at != std::string::npos) {
        path = rest.substr(at);
        rest = rest.substr(0, at);
    }
    std::string port;
    // (the ':' of an IPv6 address is inside its brackets)
    if (const size_t at = rest.rfind(':'); at != std::string::npos && rest.find(']', at) == std::string::npos) {
        port = rest.substr(at + 1);
        rest = rest.substr(0, at);
    }
    const std::string host = lowered(rest);
    if (host.empty() || target.opaque || target.host.empty()) return false;

    if (!schemeMatches(scheme.empty() ? self.scheme : scheme, target.scheme)) return false;
    if (host != "*") {
        if (host.compare(0, 2, "*.") == 0) {
            if (!endsWith(target.host, host.substr(1)) || target.host.size() == host.size() - 1) return false;
        } else if (host != target.host) {
            return false;
        }
    }
    if (port.empty()) {
        if (target.port != defaultPort(target.scheme)) return false;
    } else if (port != "*") {
        if (port.find_first_not_of("0123456789") != std::string::npos || port.size() > 5) return false;
        const int wanted = std::stoi(port);
        if (wanted != target.port && !(wanted == 80 && target.port == 443 && target.scheme == "https")) return false;
    }
    if (path.empty() || path == "/" || redirected) return true;
    const std::string have = pathOf(url);
    if (path.back() == '/') return have.compare(0, path.size(), path) == 0;
    return have == path;
}

bool selfMatches(const Security::Origin& target, const Security::Origin& self) {
    if (self.opaque || target.opaque) return false;
    if (self.sameOriginWith(target)) return true;
    // The same host at the default ports, over the same or a safer scheme
    return self.host == target.host && schemeMatches(self.scheme, target.scheme) &&
           self.port == defaultPort(self.scheme) && target.port == defaultPort(target.scheme);
}

}  // namespace

size_t memoryOf(const ContentPolicies& policies) {
    size_t bytes = 0;
    for (const ContentPolicy& policy : policies) {
        bytes += sizeof(policy) + (policy.sandbox ? policy.sandbox->size() : 0);
        for (const auto* sources : {&policy.frameAncestors, &policy.frameSources}) {
            if (!*sources) continue;
            for (const std::string& source : **sources) bytes += sizeof(source) + source.size();
        }
    }
    return bytes;
}

ContentPolicy parsePolicy(const std::string& text) {
    ContentPolicy policy;
    std::optional<ContentPolicy::Sources> frameSrc, childSrc, defaultSrc;
    for (const std::string& directive : split(text, ';')) {
        std::vector<std::string> parts = words(directive);
        if (parts.empty()) continue;
        const std::string name = lowered(parts.front());
        parts.erase(parts.begin());
        const auto first = [&parts](std::optional<ContentPolicy::Sources>& sources) {
            if (!sources) sources = std::move(parts);
        };
        if (name == "frame-ancestors") first(policy.frameAncestors);
        else if (name == "frame-src") first(frameSrc);
        else if (name == "child-src") first(childSrc);
        else if (name == "default-src") first(defaultSrc);
        else if (name == "sandbox" && !policy.sandbox) {
            std::string tokens;
            for (const std::string& token : parts) tokens += (tokens.empty() ? "" : " ") + token;
            policy.sandbox = tokens;
        }
    }
    policy.frameSources = frameSrc ? std::move(frameSrc) : childSrc ? std::move(childSrc) : std::move(defaultSrc);
    return policy;
}

ContentPolicies policiesOf(const HeaderList& headers) {
    ContentPolicies out;
    for (const auto& [name, value] : headers) {
        if (lowered(name) != "content-security-policy") continue;
        for (const std::string& text : split(value, ',')) {
            ContentPolicy policy = parsePolicy(text);
            if (!policy.empty()) out.push_back(std::move(policy));
        }
    }
    return out;
}

void addMetaPolicy(ContentPolicies& policies, const std::string& content) {
    ContentPolicy policy = parsePolicy(content);   // (one policy: a comma is part of a source here)
    policy.frameAncestors.reset();
    policy.sandbox.reset();
    if (!policy.empty()) policies.push_back(std::move(policy));
}

bool sourcesMatch(const std::vector<std::string>& sources, const std::string& url, const std::string& self,
                  bool redirected) {
    const std::string scheme = Security::schemeOf(url);
    const Security::Origin target = Security::originOf(url), own = Security::originOf(self);
    for (const std::string& source : sources) {
        const std::string word = lowered(source);
        if (word == "'none'") continue;   // (it only means something alone, and then nothing matches)
        if (word == "*") {
            if (scheme == "http" || scheme == "https" || scheme == "ws" || scheme == "wss" ||
                (!own.scheme.empty() && scheme == own.scheme))
                return true;
            continue;
        }
        if (word == "'self'") {
            if (selfMatches(target, own)) return true;
            continue;
        }
        if (word.front() == '\'') continue;   // nonces, hashes and keywords say nothing of frames
        if (word.back() == ':' && word.find('/') == std::string::npos) {
            if (schemeMatches(word.substr(0, word.size() - 1), scheme)) return true;
            continue;
        }
        if (hostSourceMatches(source, url, target, own, redirected)) return true;
    }
    return false;
}

bool mayFrame(const ContentPolicies& policies, const std::string& self, const std::string& url, bool redirected) {
    if (Security::schemeOf(url) == "about" || Security::schemeOf(url) == "javascript") return true;
    return std::all_of(policies.begin(), policies.end(), [&](const ContentPolicy& policy) {
        return !policy.frameSources || sourcesMatch(*policy.frameSources, url, self, redirected);
    });
}

bool mayBeFramed(const HeaderList& headers, const std::string& url, const std::vector<std::string>& ancestorOrigins) {
    bool decided = false;
    for (const ContentPolicy& policy : policiesOf(headers)) {
        if (!policy.frameAncestors) continue;
        decided = true;
        for (const std::string& ancestor : ancestorOrigins) {
            // (no source has an opaque origin)
            if (ancestor == "null" || !sourcesMatch(*policy.frameAncestors, ancestor, url)) return false;
        }
    }
    if (decided) return true;

    std::vector<std::string> options;
    for (const auto& [name, value] : headers) {
        if (lowered(name) != "x-frame-options") continue;
        for (const std::string& option : split(lowered(value), ',')) {
            if (std::find(options.begin(), options.end(), option) == options.end()) options.push_back(option);
        }
    }
    auto known = [](const std::string& o) { return o == "deny" || o == "sameorigin" || o == "allowall"; };
    // Values that contradict each other: the strictest reading
    if (options.size() > 1) return std::none_of(options.begin(), options.end(), known);
    if (options.empty()) return true;
    if (options.front() == "deny") return false;
    if (options.front() != "sameorigin") return true;
    return std::all_of(ancestorOrigins.begin(), ancestorOrigins.end(), [&](const std::string& ancestor) {
        return ancestor != "null" && Security::sameOrigin(ancestor, url);
    });
}

SandboxLimits sandboxLimits(const std::string& attribute, const SandboxLimits& around) {
    const std::vector<std::string> tokens = words(lowered(attribute));
    const auto allows = [&](const char* name) { return std::find(tokens.begin(), tokens.end(), name) != tokens.end(); };
    SandboxLimits limits;
    limits.downloads = around.downloads || !allows("allow-downloads");
    limits.popupsKeepIt = around.popupsKeepIt || !allows("allow-popups-to-escape-sandbox");
    return limits;
}

std::optional<bool> allowAttributeGives(const std::string& allow, const std::string& feature, const std::string& url,
                                        const std::string& src, const std::string& self) {
    for (const std::string& directive : split(allow, ';')) {
        const std::vector<std::string> parts = words(directive);
        if (parts.empty() || lowered(parts.front()) != feature) continue;
        if (parts.size() == 1) return Security::sameOrigin(src, url);   // 'src' is meant
        return std::any_of(parts.begin() + 1, parts.end(), [&](const std::string& part) {
            const std::string word = lowered(part);
            if (word == "*") return true;
            if (word == "'self'") return Security::sameOrigin(self, url);
            if (word == "'src'") return Security::sameOrigin(src, url);
            return word.front() != '\'' && Security::sameOrigin(part, url);
        });
    }
    return std::nullopt;
}

}  // namespace ZepraBrowser::FramePolicy
