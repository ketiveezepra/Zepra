// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file storage_key.cpp
 * @brief See storage_key.hpp
 */

#include "broker/storage_key.hpp"

#include "scripting/web_storage.hpp"

namespace ZepraBrowser::Broker {

std::string storageKeyOf(const FrameRecord& record) {
    if (record.opaqueOrigin) return {};
    // (a file's origin is opaque: its data goes by its address, as written)
    if (record.kind == Requester::File) return Zepra::WebCore::storageOriginOf(record.documentUrl);
    return record.origin.opaque ? std::string() : record.origin.serialize();
}

std::string storageKeyForUrl(const std::string& url) {
    const bool local = Security::schemeOf(url) == "file";
    if (!local && Security::isHttpScheme(url) && !hostIsUnambiguous(settledUrl(url))) return {};
    return storageKeyOf(FrameRecord::forDocument(-1, -1, local ? url : settledUrl(url), false, ""));
}

} // namespace ZepraBrowser::Broker
