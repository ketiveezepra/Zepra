// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// The parts of zepra::os that are the same on every system.

#include "zepra/os/fs.h"
#include "zepra/os/net.h"
#include "zepra/os/paths.h"

#include <cstring>
#include <string_view>

namespace zepra::os {

namespace {
std::string g_overrides[4];
std::string g_userName;
}

namespace detail {
const std::string* overrideFor(PathKind kind) {
    const std::string& v = g_overrides[static_cast<int>(kind)];
    return v.empty() ? nullptr : &v;
}
const std::string& userName() { return g_userName; }
} // namespace detail

void setOverride(PathKind kind, std::string value) {
    g_overrides[static_cast<int>(kind)] = std::move(value);
}

void setUserName(std::string name) {
    // A path component, never a path: no '/', no "..", nothing empty
    if (name.find('/') != std::string::npos || name == "." || name == "..") name.clear();
    g_userName = std::move(name);
}

int applyPathArguments(int argc, const char* const* argv) {
    struct Opt { const char* prefix; PathKind kind; };
    static const Opt opts[] = {
        {"--profile=", PathKind::Profile},
        {"--cache=", PathKind::Cache},
        {"--downloads=", PathKind::Downloads},
        {"--font-dir=", PathKind::FontDir},
    };
    int used = 0;
    for (int i = 1; i < argc && argv[i]; i++) {
        std::string_view arg(argv[i]);
        bool matched = false;
        for (const auto& o : opts) {
            size_t n = std::strlen(o.prefix);
            if (arg.size() > n && arg.substr(0, n) == o.prefix) {
                setOverride(o.kind, std::string(arg.substr(n)));
                matched = true;
                break;
            }
        }
        if (!matched && arg.size() > 7 && arg.substr(0, 7) == "--user=") {
            setUserName(std::string(arg.substr(7)));
            matched = true;
        }
        if (matched) used++;
    }
    return used;
}

std::string joinPath(std::string_view a, std::string_view b) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);
    std::string out(a);
    if (out.back() != '/') out += '/';
    while (!b.empty() && b.front() == '/') b.remove_prefix(1);
    out += b;
    return out;
}

bool parseIpv4(const std::string& text, Ipv4& out) {
    int part = 0;
    int value = -1;
    for (size_t i = 0; i <= text.size(); i++) {
        char c = i < text.size() ? text[i] : '.';
        if (c >= '0' && c <= '9') {
            if (value > 0 && value * 10 + (c - '0') > 255) return false;
            if (value == 0) return false;  // no leading zeros (octal ambiguity)
            value = (value < 0 ? 0 : value * 10) + (c - '0');
        } else if (c == '.') {
            if (value < 0 || part > 3) return false;
            out.b[part++] = static_cast<uint8_t>(value);
            value = -1;
        } else {
            return false;
        }
    }
    return part == 4;
}

} // namespace zepra::os
