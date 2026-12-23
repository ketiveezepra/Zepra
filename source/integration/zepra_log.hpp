// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file zepra_log.hpp
 * @brief Optional diagnostic logging, chosen with the ZEPRA_LOG variable
 *
 * ZEPRA_LOG is a comma-separated list of categories:
 *   net   every request and its answer ("[Browser] GET ...")
 *   perf  layout passes and frame scheduling
 *   all   everything
 * Unset (the default) keeps these quiet; errors are always printed.
 */

#include <string>

namespace ZepraBrowser::Log {

enum Category : unsigned {
    Net = 1u << 0,
    Perf = 1u << 1,
    All = ~0u,
};

/// The categories named in `spec` ("net,perf", "all"); unknown names are ignored
unsigned parseCategories(const std::string& spec);

/// Whether ZEPRA_LOG turned `category` on (read once, thread-safe)
bool enabled(Category category);

} // namespace ZepraBrowser::Log
