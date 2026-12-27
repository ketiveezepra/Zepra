// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file data_view.cpp
 * @brief JavaScript DataView (ECMA-262 25.3)
 */

#include "builtins/data_view.hpp"
#include "builtins/typed_array_internal.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace Zepra::Builtins {

DataViewObject::DataViewObject(ArrayBufferObject* buffer, size_t byteOffset, size_t byteLength)
    : Object(Runtime::ObjectType::DataView)
    , buffer_(buffer ? buffer : new ArrayBufferObject(size_t(0)))
    , byteOffset_(byteOffset)
    , byteLength_(byteLength)
    , lengthTracking_(false) {
    gcWrite(buffer_);
}

DataViewObject::DataViewObject(ArrayBufferObject* buffer, size_t byteOffset, LengthTracking)
    : Object(Runtime::ObjectType::DataView)
    , buffer_(buffer ? buffer : new ArrayBufferObject(size_t(0)))
    , byteOffset_(byteOffset)
    , byteLength_(0)
    , lengthTracking_(true) {
    gcWrite(buffer_);
}

namespace TypedArrays {

namespace {

DataViewObject* thisView(const FunctionCallInfo& info, const std::string& method) {
    const Value self = info.thisValue();
    auto* view = self.isObject() && self.asObject()->objectType() == ObjectType::DataView
        ? dynamic_cast<DataViewObject*>(self.asObject()) : nullptr;
    if (!view) throwType("Method DataView.prototype." + method + " called on incompatible receiver");
    return view;
}

/// "Float32" for Float32Array
std::string elementName(TypedArrayType type) {
    const std::string name = typedArrayName(type);
    return name.substr(0, name.size() - 5);
}

/// The bytes of the element at `requestIndex`, once the view and the index are checked
uint8_t* viewBytes(DataViewObject* view, uint64_t index, size_t elementSize, const std::string& method) {
    if (view->isOutOfBounds()) throwType("DataView.prototype." + method + ": the view's buffer is detached or too short");
    if (index + elementSize > view->byteLength()) throwRange("Offset is outside the bounds of the DataView");
    return view->data() + index;
}

/// GetViewValue (25.3.1.5)
template<TypedArrayType type>
Value getValue(Realm&, const FunctionCallInfo& info) {
    const std::string method = "get" + elementName(type);
    DataViewObject* view = thisView(info, method);
    const uint64_t index = toIndex(info.argument(0), "DataView offset");
    const bool littleEndian = info.argument(1).toBoolean();
    const size_t size = bytesPerElement(type);
    const uint8_t* bytes = viewBytes(view, index, size, method);
    uint8_t raw[8];
    std::memcpy(raw, bytes, size);
    if (littleEndian != (std::endian::native == std::endian::little)) std::reverse(raw, raw + size);
    return readElement(type, raw);
}

/// SetViewValue (25.3.1.6)
template<TypedArrayType type>
Value setValue(Realm&, const FunctionCallInfo& info) {
    const std::string method = "set" + elementName(type);
    DataViewObject* view = thisView(info, method);
    const uint64_t index = toIndex(info.argument(0), "DataView offset");
    const Value numeric = toElementValue(type, info.argument(1));
    const bool littleEndian = info.argument(2).toBoolean();
    const size_t size = bytesPerElement(type);
    uint8_t* bytes = viewBytes(view, index, size, method);
    uint8_t raw[8];
    writeElement(type, raw, numeric);
    if (littleEndian != (std::endian::native == std::endian::little)) std::reverse(raw, raw + size);
    std::memcpy(bytes, raw, size);
    return Value::undefined();
}

template<TypedArrayType type>
void defineAccessors(Object* prototype, Realm* realm) {
    defineRealmMethod(prototype, realm, "get" + elementName(type), getValue<type>, 1);
    defineRealmMethod(prototype, realm, "set" + elementName(type), setValue<type>, 2);
}

} // namespace

void installDataView(Object* global, Realm* realm) {
    auto* prototype = new Object();
    prototype->setPrototype(realm->objectPrototype);

    auto* constructor = new Function("DataView", [prototype](const FunctionCallInfo& info) -> Value {
        // `new DataView()` arrives with a fresh object inheriting from the prototype; a plain call does not
        const Value self = info.thisValue();
        if (!isObjectValue(self) || !inheritsFrom(self.asObject(), prototype)) {
            throwType("Constructor DataView requires 'new'");
        }
        ArrayBufferObject* buffer = asArrayBuffer(info.argument(0));
        if (!buffer) throwType("First argument to DataView constructor must be an ArrayBuffer");
        const uint64_t offset = toIndex(info.argument(1), "DataView offset");
        if (buffer->isDetached()) throwType("Cannot make a DataView of a detached ArrayBuffer");
        const uint64_t bufferByteLength = buffer->byteLength();
        if (offset > bufferByteLength) {
            throwRange("Start offset " + std::to_string(offset) + " is outside the bounds of the buffer");
        }
        const Value length = info.argument(2);
        DataViewObject* view;
        if (length.isUndefined()) {
            view = buffer->isResizable()
                ? new DataViewObject(buffer, static_cast<size_t>(offset), DataViewObject::LengthTracking{})
                : new DataViewObject(buffer, static_cast<size_t>(offset), static_cast<size_t>(bufferByteLength - offset));
        } else {
            const uint64_t viewByteLength = toIndex(length, "DataView length");
            if (viewByteLength > kMaxByteLength || offset + viewByteLength > bufferByteLength) {
                throwRange("Invalid DataView length " + std::to_string(viewByteLength));
            }
            // The conversion ran script: the buffer is looked at again as it is now
            if (buffer->isDetached()) throwType("Cannot make a DataView of a detached ArrayBuffer");
            if (offset + viewByteLength > buffer->byteLength()) {
                throwRange("Invalid DataView length " + std::to_string(viewByteLength));
            }
            view = new DataViewObject(buffer, static_cast<size_t>(offset), static_cast<size_t>(viewByteLength));
        }
        view->setPrototype(self.asObject()->prototype());
        return Value::object(view);
    }, 1);
    constructor->retain(prototype);
    constructor->retain(realm);
    defineConstant(constructor, "prototype", Value::object(prototype));
    defineHidden(prototype, "constructor", Value::object(constructor));
    defineHiddenReadOnly(prototype, toStringTagKey(), makeString("DataView"));

    defineRealmGetter(prototype, realm, "buffer", "buffer", [](Realm&, const FunctionCallInfo& info) -> Value {
        return Value::object(thisView(info, "buffer")->buffer());
    });
    defineRealmGetter(prototype, realm, "byteLength", "byteLength", [](Realm&, const FunctionCallInfo& info) -> Value {
        DataViewObject* view = thisView(info, "byteLength");
        if (view->isOutOfBounds()) throwType("DataView.prototype.byteLength: the view's buffer is detached or too short");
        return Value::number(static_cast<double>(view->byteLength()));
    });
    defineRealmGetter(prototype, realm, "byteOffset", "byteOffset", [](Realm&, const FunctionCallInfo& info) -> Value {
        DataViewObject* view = thisView(info, "byteOffset");
        if (view->isOutOfBounds()) throwType("DataView.prototype.byteOffset: the view's buffer is detached or too short");
        return Value::number(static_cast<double>(view->byteOffset()));
    });

    defineAccessors<TypedArrayType::BigInt64>(prototype, realm);
    defineAccessors<TypedArrayType::BigUint64>(prototype, realm);
    defineAccessors<TypedArrayType::Float16>(prototype, realm);
    defineAccessors<TypedArrayType::Float32>(prototype, realm);
    defineAccessors<TypedArrayType::Float64>(prototype, realm);
    defineAccessors<TypedArrayType::Int8>(prototype, realm);
    defineAccessors<TypedArrayType::Int16>(prototype, realm);
    defineAccessors<TypedArrayType::Int32>(prototype, realm);
    defineAccessors<TypedArrayType::Uint8>(prototype, realm);
    defineAccessors<TypedArrayType::Uint16>(prototype, realm);
    defineAccessors<TypedArrayType::Uint32>(prototype, realm);

    defineHidden(global, "DataView", Value::object(constructor));
}

} // namespace TypedArrays

} // namespace Zepra::Builtins
