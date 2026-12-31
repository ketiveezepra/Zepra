// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_key.hpp
 * @brief Whose storage a document uses: one answer for everything that is kept
 *
 * Files on disk are named by these keys, so an origin's key never changes.
 */

#pragma once

#include "broker/frame_registry.hpp"

#include <string>

namespace ZepraBrowser::Broker {

/// The key of the document's data: its origin ("https://a.test:8080"), for a
/// local file the file ("file:///home/a/b.html"). "" for a sandboxed document,
/// data:, an error page: nobody shares with it.
std::string storageKeyOf(const FrameRecord& record);

/// The key a document at `url` would have. For the browser's own panels,
/// never for a page.
std::string storageKeyForUrl(const std::string& url);

} // namespace ZepraBrowser::Broker
