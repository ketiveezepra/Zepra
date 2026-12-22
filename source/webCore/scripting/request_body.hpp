// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file request_body.hpp
 * @brief Bytes behind script bodies: BodyInit for fetch() and
 *        XMLHttpRequest, Blobs, and FormData as multipart/form-data.
 *        Pages and workers share it.
 */

#pragma once

#include "runtime/objects/value.hpp"

#include <string>

namespace Zepra::Runtime {
class Object;
class VM;
}

namespace Zepra::WebCore {

/**
 * @brief A BodyInit's bytes and the Content-Type it implies (Fetch "extract
 * a body"); the type is empty when the body implies none.
 *
 * Strings are UTF-8 text, buffers and views their bytes, a Blob its bytes and
 * type, URLSearchParams its serialization, FormData multipart/form-data;
 * other objects their string.
 */
void extractBody(Runtime::VM* vm, const Runtime::Value& body, std::string& bytes, std::string& contentType);

/// The bytes of a Blob or File (script objects, script_context.cpp); false for anything else
bool readBlobBytes(const Runtime::Object* object, std::string& bytes);

/// Gives `blob` (an object inheriting Blob.prototype) its bytes, type and size
void setBlobBytes(Runtime::VM* vm, Runtime::Object* blob, const std::string& bytes, const std::string& type);

/// A new Blob in `vm`'s realm
Runtime::Value makeBlob(Runtime::VM* vm, const std::string& bytes, const std::string& type);

/// A new ArrayBuffer in `vm`'s realm holding `bytes`
Runtime::Value makeArrayBuffer(Runtime::VM* vm, const std::string& bytes);

} // namespace Zepra::WebCore
