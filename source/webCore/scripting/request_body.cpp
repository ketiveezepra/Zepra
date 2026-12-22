// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file request_body.cpp
 * @brief See request_body.hpp
 */

#include "scripting/request_body.hpp"

#include "builtins/data_view.hpp"
#include "builtins/typed_array.hpp"
#include "runtime/execution/vm.hpp"
#include "runtime/objects/object.hpp"

#include <cstring>
#include <random>

namespace Zepra::WebCore {

using namespace Zepra::Runtime;
namespace B = Zepra::Builtins;

namespace {

/// The property a Blob's Uint8Array is kept under (kPlatformShims makes it)
constexpr const char* kBlobBytes = "__blobBytes";

Object* realmPrototypeOf(VM* vm, const char* name) {
    Value ctor = vm->getGlobal(name);
    Value proto = ctor.isObject() ? ctor.asObject()->get("prototype") : Value::undefined();
    return proto.isObject() ? proto.asObject() : nullptr;
}

B::ArrayBufferObject* newBuffer(VM* vm, const std::string& bytes) {
    auto* buffer = collectable(new B::ArrayBufferObject(bytes.size()));
    if (!bytes.empty()) std::memcpy(buffer->data(), bytes.data(), bytes.size());
    if (Object* proto = realmPrototypeOf(vm, "ArrayBuffer")) buffer->setPrototype(proto);
    return buffer;
}

/// Line breaks become CRLF (HTML "constructing the entry list" for multipart)
std::string normalizeNewlines(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r') {
            out += "\r\n";
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
        } else if (text[i] == '\n') {
            out += "\r\n";
        } else {
            out += text[i];
        }
    }
    return out;
}

/// A name or filename inside the quotes of Content-Disposition
std::string escapeName(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '\n') out += "%0A";
        else if (c == '\r') out += "%0D";
        else if (c == '"') out += "%22";
        else out += c;
    }
    return out;
}

/// A value placed on a header line of its own: no line breaks
std::string headerValue(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c != '\r' && c != '\n') out += c;
    }
    return out;
}

std::string newBoundary() {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    static thread_local std::mt19937_64 random{std::random_device{}()};
    std::uniform_int_distribution<size_t> pick(0, sizeof(kAlphabet) - 2);
    std::string boundary = "----ZepraFormBoundary";
    for (int i = 0; i < 24; ++i) boundary += kAlphabet[pick(random)];
    return boundary;
}

/// FormData's entries as multipart/form-data (HTML §4.10.21.8)
void writeMultipart(const Object* entries, const std::string& boundary, std::string& out) {
    for (size_t i = 0; i < entries->length(); ++i) {
        Value entry = entries->get(static_cast<uint32_t>(i));
        if (!entry.isObject()) continue;
        const std::string name = entry.asObject()->get(uint32_t{0}).toString();
        Value value = entry.asObject()->get(uint32_t{1});
        out += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" +
               escapeName(normalizeNewlines(name)) + "\"";
        std::string bytes;
        if (value.isObject() && readBlobBytes(value.asObject(), bytes)) {
            Value filename = value.asObject()->get("name");
            Value type = value.asObject()->get("type");
            std::string mime = type.isString() ? headerValue(type.toString()) : "";
            out += "; filename=\"" + escapeName(filename.isString() ? filename.toString() : "blob") +
                   "\"\r\nContent-Type: " + (mime.empty() ? "application/octet-stream" : mime) + "\r\n\r\n" + bytes;
        } else {
            out += "\r\n\r\n" + normalizeNewlines(value.toString());
        }
        out += "\r\n";
    }
    out += "--" + boundary + "--\r\n";
}

}  // namespace

bool readBlobBytes(const Object* object, std::string& bytes) {
    if (!object) return false;
    Value stored = object->get(kBlobBytes);
    auto* view = stored.isObject() ? dynamic_cast<B::TypedArrayObject*>(stored.asObject()) : nullptr;
    if (!view) return false;
    bytes.assign(reinterpret_cast<const char*>(view->data()), view->byteLength());
    return true;
}

void setBlobBytes(VM* vm, Object* blob, const std::string& bytes, const std::string& type) {
    auto* view = collectable(new B::TypedArrayObject(newBuffer(vm, bytes), B::TypedArrayType::Uint8, 0, bytes.size()));
    if (Object* proto = realmPrototypeOf(vm, "Uint8Array")) view->setPrototype(proto);
    PropertyDescriptor hidden;
    hidden.value = Value::object(view);
    hidden.attributes = PropertyAttribute::Writable | PropertyAttribute::Configurable;
    blob->defineProperty(kBlobBytes, hidden);
    blob->set("size", Value::number(static_cast<double>(bytes.size())));
    blob->set("type", Value::string(collectable(new String(type))));
}

Value makeBlob(VM* vm, const std::string& bytes, const std::string& type) {
    auto* blob = collectable(new Object());
    if (Object* proto = realmPrototypeOf(vm, "Blob")) blob->setPrototype(proto);
    setBlobBytes(vm, blob, bytes, type);
    return Value::object(blob);
}

Value makeArrayBuffer(VM* vm, const std::string& bytes) {
    return Value::object(newBuffer(vm, bytes));
}

void extractBody(VM* vm, const Value& body, std::string& bytes, std::string& contentType) {
    contentType.clear();
    bytes.clear();
    if (body.isNullOrUndefined()) return;
    if (!body.isObject()) {
        bytes = body.toString();
        contentType = "text/plain;charset=UTF-8";
        return;
    }
    Object* object = body.asObject();
    if (auto* view = dynamic_cast<B::TypedArrayObject*>(object)) {
        bytes.assign(reinterpret_cast<const char*>(view->data()), view->byteLength());
        return;
    }
    if (auto* buffer = dynamic_cast<B::ArrayBufferObject*>(object)) {
        bytes.assign(reinterpret_cast<const char*>(buffer->data()), buffer->byteLength());
        return;
    }
    if (auto* view = dynamic_cast<B::DataViewObject*>(object)) {
        bytes.assign(reinterpret_cast<const char*>(view->buffer()->data() + view->byteOffset()), view->byteLength());
        return;
    }
    if (readBlobBytes(object, bytes)) {
        Value type = object->get("type");
        if (type.isString()) contentType = headerValue(type.toString());
        return;
    }
    Value entries = object->get("__entries");  // FormData
    if (entries.isObject() && entries.asObject()->isArray()) {
        const std::string boundary = newBoundary();
        writeMultipart(entries.asObject(), boundary, bytes);
        contentType = "multipart/form-data; boundary=" + boundary;
        return;
    }
    Value ctor = object->get("constructor");
    if (ctor.isObject() && ctor.asObject()->get("name").toString() == "URLSearchParams") contentType = "application/x-www-form-urlencoded;charset=UTF-8";
    else contentType = "text/plain;charset=UTF-8";
    bytes = vm ? vm->toPrimitiveValue(body, true).toString() : body.toString();
}

} // namespace Zepra::WebCore
