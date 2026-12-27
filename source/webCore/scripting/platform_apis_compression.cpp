// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file platform_apis_compression.cpp
 * @brief zlib behind CompressionStream and DecompressionStream
 */

#include "scripting/platform_apis_compression.hpp"

#if __has_include(<zlib.h>)
#include <zlib.h>
#define ZEPRA_STREAM_CODEC_ZLIB 1
#endif

namespace Zepra::WebCore {

bool StreamCodec::parseFormat(const std::string& name, Format& format) {
    if (name == "gzip") format = Format::Gzip;
    else if (name == "deflate") format = Format::Deflate;
    else if (name == "deflate-raw") format = Format::DeflateRaw;
    else return false;
    return true;
}

#ifdef ZEPRA_STREAM_CODEC_ZLIB

namespace {

// zlib's windowBits: 15 is the zlib format, +16 gzip, negative raw DEFLATE
int windowBits(StreamCodec::Format format) {
    switch (format) {
        case StreamCodec::Format::Gzip: return 15 + 16;
        case StreamCodec::Format::Deflate: return 15;
        case StreamCodec::Format::DeflateRaw: return -15;
    }
    return 15;
}

constexpr size_t kChunk = 32 * 1024;

class Deflater final : public StreamCodec {
public:
    explicit Deflater(Format format) {
        ok_ = deflateInit2(&z_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits(format), 8, Z_DEFAULT_STRATEGY) == Z_OK;
    }
    ~Deflater() override {
        if (ok_) deflateEnd(&z_);
    }
    bool usable() const { return ok_; }

    bool write(const uint8_t* data, size_t size, std::string& out, std::string& error) override {
        return run(data, size, Z_NO_FLUSH, out, error);
    }
    bool finish(std::string& out, std::string& error) override { return run(nullptr, 0, Z_FINISH, out, error); }

private:
    bool run(const uint8_t* data, size_t size, int flush, std::string& out, std::string& error) {
        if (!ok_ || finished_) {
            error = "The compression stream is closed";
            return false;
        }
        unsigned char buffer[kChunk];
        // zlib counts input in uInt: feed a large chunk in parts
        do {
            const size_t part = size > 0x40000000u ? 0x40000000u : size;
            z_.next_in = part ? const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data)) : Z_NULL;
            z_.avail_in = static_cast<uInt>(part);
            data += part;
            size -= part;
            const int mode = size ? Z_NO_FLUSH : flush;
            int result = Z_OK;
            do {
                z_.next_out = buffer;
                z_.avail_out = sizeof(buffer);
                result = deflate(&z_, mode);
                if (result == Z_STREAM_ERROR) {
                    error = "Compression failed";
                    return false;
                }
                out.append(reinterpret_cast<const char*>(buffer), sizeof(buffer) - z_.avail_out);
            } while (z_.avail_out == 0 || (mode == Z_FINISH && result != Z_STREAM_END));
        } while (size);
        if (flush == Z_FINISH) finished_ = true;
        return true;
    }

    z_stream z_{};
    bool ok_ = false;
    bool finished_ = false;
};

class Inflater final : public StreamCodec {
public:
    explicit Inflater(Format format) { ok_ = inflateInit2(&z_, windowBits(format)) == Z_OK; }
    ~Inflater() override {
        if (ok_) inflateEnd(&z_);
    }
    bool usable() const { return ok_; }

    bool write(const uint8_t* data, size_t size, std::string& out, std::string& error) override {
        if (!ok_ || failed_) {
            error = "The compressed input is not valid";
            return false;
        }
        unsigned char buffer[kChunk];
        while (size) {
            if (ended_) {
                failed_ = true;
                error = "Unexpected input after the end of the compressed stream";
                return false;
            }
            const size_t part = size > 0x40000000u ? 0x40000000u : size;
            z_.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
            z_.avail_in = static_cast<uInt>(part);
            int result = Z_OK;
            do {
                z_.next_out = buffer;
                z_.avail_out = sizeof(buffer);
                result = inflate(&z_, Z_NO_FLUSH);
                if (result != Z_OK && result != Z_STREAM_END && result != Z_BUF_ERROR) {
                    failed_ = true;
                    error = "The compressed input is not valid";
                    return false;
                }
                out.append(reinterpret_cast<const char*>(buffer), sizeof(buffer) - z_.avail_out);
            } while (result != Z_STREAM_END && (z_.avail_out == 0 || z_.avail_in > 0) && result != Z_BUF_ERROR);
            const size_t used = part - z_.avail_in;
            data += used;
            size -= used;
            if (result == Z_STREAM_END) ended_ = true;
            // No progress on input that is left: only possible past the end
            else if (used == 0 && part > 0) break;
        }
        return true;
    }

    bool finish(std::string&, std::string& error) override {
        if (!ok_ || failed_ || !ended_) {
            error = "The compressed input ended before the end of the stream";
            return false;
        }
        return true;
    }

private:
    z_stream z_{};
    bool ok_ = false;
    bool ended_ = false;
    bool failed_ = false;
};

}  // namespace

bool StreamCodec::available() { return true; }

std::unique_ptr<StreamCodec> StreamCodec::create(Format format, bool decompress) {
    if (decompress) {
        auto codec = std::make_unique<Inflater>(format);
        if (!codec->usable()) return nullptr;
        return codec;
    }
    auto codec = std::make_unique<Deflater>(format);
    if (!codec->usable()) return nullptr;
    return codec;
}

#else

bool StreamCodec::available() { return false; }
std::unique_ptr<StreamCodec> StreamCodec::create(Format, bool) { return nullptr; }

#endif

} // namespace Zepra::WebCore
