// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "zepra_log.hpp"

#include <cctype>
#include <cstdlib>
#include <sstream>

namespace ZepraBrowser::Log {

unsigned parseCategories(const std::string& spec) {
    unsigned mask = 0;
    std::stringstream list(spec);
    std::string name;
    while (std::getline(list, name, ',')) {
        std::string word;
        for (char c : name) {
            if (!std::isspace(static_cast<unsigned char>(c))) word += (char)std::tolower(static_cast<unsigned char>(c));
        }
        if (word == "net") mask |= Net;
        else if (word == "perf") mask |= Perf;
        else if (word == "all" || word == "1" || word == "debug") mask |= All;
    }
    return mask;
}

bool enabled(Category category) {
    static const unsigned mask = [] {
        const char* spec = std::getenv("ZEPRA_LOG");
        return spec ? parseCategories(spec) : 0u;
    }();
    return (mask & category) != 0;
}

} // namespace ZepraBrowser::Log
