// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_compression.hpp
 * @brief The codec behind CompressionStream and DecompressionStream
 *        (Compression Standard): "gzip" (RFC 1952), "deflate" (the zlib
 *        format, RFC 1950) and "deflate-raw" (RFC 1951), a chunk at a time
 *
 * Built on zlib. Where zlib's header is not there at build time
 * available() is false, create() returns null and the page gets no
 * CompressionStream at all.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace Zepra::WebCore {

class StreamCodec {
public:
    enum class Format { Gzip, Deflate, DeflateRaw };

    static bool available();
    /// The format a CompressionStream constructor names; false for any other string
    static bool parseFormat(const std::string& name, Format& format);
    /// A compressor, or with `decompress` a decompressor; null when unavailable
    static std::unique_ptr<StreamCodec> create(Format format, bool decompress);

    virtual ~StreamCodec() = default;
    /// Takes a chunk and appends the output that is ready to `out`. False,
    /// with `error` set, for input that is not valid (a decompressor only):
    /// corrupt data, or bytes after the end of the compressed stream.
    virtual bool write(const uint8_t* data, size_t size, std::string& out, std::string& error) = 0;
    /// The input is over: appends the rest of the output. False when a
    /// decompressor's input stopped before its end.
    virtual bool finish(std::string& out, std::string& error) = 0;
};

} // namespace Zepra::WebCore
