// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file mapped_file.hpp
 * @brief A whole file as read-only memory
 */

#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace Zepra::Os {

/// The file's bytes, valid until the process ends; empty when it is no
/// ordinary file, has no bytes or cannot be read
std::span<const uint8_t> mapFileForGood(const std::string& path);

} // namespace Zepra::Os
