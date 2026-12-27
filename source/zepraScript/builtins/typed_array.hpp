#pragma once

/**
 * @file typed_array.hpp
 * @brief JavaScript ArrayBuffer and TypedArray builtins (ECMA-262 25.1, 23.2)
 *
 * A TypedArrayObject is a view of an ArrayBufferObject: indexed reads and
 * writes (`ta[i]`) go straight to the buffer bytes, and length, byteLength,
 * byteOffset and buffer are accessors on %TypedArray%.prototype.
 *
 * A buffer can be detached (transfer()) or resized (a resizable buffer), so a
 * view never keeps a pointer or a length of its own beyond what it was made
 * with: length() and data() answer from the buffer as it is now.
 */

#include "../config.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include <vector>
#include <cstdint>

namespace Zepra::Runtime { class Context; class Function; }

namespace Zepra::Builtins {

using Runtime::Value;
using Runtime::Object;
using Runtime::ObjectType;

/**
 * @brief ArrayBuffer - raw binary data container
 */
class ArrayBufferObject : public Object {
public:
    /** A fixed-length buffer of `byteLength` zero bytes. */
    explicit ArrayBufferObject(size_t byteLength);
    /** A fixed-length buffer that takes over `bytes`. */
    explicit ArrayBufferObject(std::vector<uint8_t>&& bytes);
    /** A resizable buffer: resize() takes any length up to `maxByteLength`. */
    ArrayBufferObject(std::vector<uint8_t>&& bytes, size_t maxByteLength);

    uint8_t* data() { return data_.data(); }
    const uint8_t* data() const { return data_.data(); }
    /** The length now: 0 once detached. */
    size_t byteLength() const { return data_.size(); }

    bool isDetached() const { return detached_; }
    bool isResizable() const { return resizable_; }
    /** The largest length resize() takes; the length itself for a fixed-length buffer. */
    size_t maxByteLength() const { return resizable_ ? maxByteLength_ : data_.size(); }

    /** DetachArrayBuffer: frees the bytes; every view of the buffer is then out of bounds. */
    void detach();
    /**
     * Sets the length of a resizable buffer; new bytes are zero. The caller
     * checks `byteLength <= maxByteLength()`. False when memory ran out (the
     * buffer is then unchanged).
     */
    bool resize(size_t byteLength);

    void slice(size_t begin, size_t end, ArrayBufferObject* target) const;

    // What was counted with gcAddOwned(): it stays counted until the cell is
    // freed, also once detach() gave the bytes back
    size_t gcOwnedBytes() const override { return countedBytes_; }

private:
    /// Counts the bytes of data_ that are not counted yet
    void countBytes();

    std::vector<uint8_t> data_;
    size_t countedBytes_ = 0;
    size_t maxByteLength_ = 0;
    bool detached_ = false;
    bool resizable_ = false;
};

/**
 * @brief TypedArray element types
 *
 * The numbers are part of the structured-clone record that pages and workers
 * exchange: new types go at the end.
 */
enum class TypedArrayType : uint8_t {
    Int8,
    Uint8,
    Uint8Clamped,
    Int16,
    Uint16,
    Int32,
    Uint32,
    Float32,
    Float64,
    BigInt64,
    BigUint64,
    Float16
};

/** How many element types there are. */
constexpr size_t kTypedArrayTypeCount = 12;

/** Bytes per element of `type` (1, 2, 4 or 8). */
size_t bytesPerElement(TypedArrayType type);

/** The constructor name of `type` ("Float32Array", ...). */
const char* typedArrayName(TypedArrayType type);

/** BigInt64 and BigUint64: their elements are BigInts, all others hold Numbers. */
inline bool isBigIntType(TypedArrayType type) {
    return type == TypedArrayType::BigInt64 || type == TypedArrayType::BigUint64;
}

/** RawBytesToNumeric: the element of `type` stored at `bytes`, in the machine's byte order. */
Value readElement(TypedArrayType type, const uint8_t* bytes);

/**
 * NumericToRawBytes: writes `numeric` as an element of `type`. `numeric` is
 * what toElementValue() returned: a Number, or a BigInt for the BigInt types.
 */
void writeElement(TypedArrayType type, uint8_t* bytes, const Value& numeric);

/**
 * ToNumber(value), or ToBigInt(value) for the BigInt types. Runs script for an
 * object (valueOf, toString) and throws what the standard says for a Symbol,
 * or for a Number where a BigInt is needed.
 */
Value toElementValue(TypedArrayType type, const Value& value);

/** The nearest IEEE 754 binary16 value, ties to even, as its 16 bits. */
uint16_t doubleToFloat16Bits(double value);
double float16BitsToDouble(uint16_t bits);

/**
 * @brief Base TypedArray - view into ArrayBuffer
 *
 * Made with a length, the view covers that many elements and is out of bounds
 * once the buffer is shorter; made length-tracking, it covers the buffer from
 * its offset to the buffer's end, whatever that becomes.
 */
class TypedArrayObject : public Object {
public:
    TypedArrayObject(ArrayBufferObject* buffer, TypedArrayType type,
                     size_t byteOffset, size_t length);

    struct LengthTracking {};
    /** A length-tracking view of a resizable buffer. */
    TypedArrayObject(ArrayBufferObject* buffer, TypedArrayType type,
                     size_t byteOffset, LengthTracking);

    // Indexed access reads and writes the buffer; other keys are ordinary
    // properties. A key that is a number's text but no element ("1.5", "-0",
    // an index past the end) is no property at all (ECMA-262 10.4.5).
    using Object::get;
    using Object::set;
    using Object::has;
    using Object::deleteProperty;
    Value get(uint32_t index) const override;
    /// TypedArraySetElement: converts the value (which may run script), then
    /// stores it when the index is still inside the array
    bool set(uint32_t index, Value value) override;
    bool has(uint32_t index) const override;
    bool deleteProperty(uint32_t index) override;
    Value get(const std::string& key) const override;
    bool set(const std::string& key, Value value) override;
    bool has(const std::string& key) const override;
    bool deleteProperty(const std::string& key) override;

    /** TypedArrayLength: the elements the view has now; 0 when out of bounds. */
    size_t length() const override {
        const size_t available = buffer_->byteLength();
        if (lengthTracking_) return byteOffset_ > available ? 0 : (available - byteOffset_) / elementSize_;
        return byteOffset_ + length_ * elementSize_ > available ? 0 : length_;
    }
    void setLength(size_t) override {}  // not settable
    size_t byteLength() const { return length() * elementSize_; }
    /** The offset the view was made with, also when it is out of bounds. */
    size_t byteOffset() const { return byteOffset_; }
    size_t bytesPerElement() const { return elementSize_; }

    /** IsTypedArrayOutOfBounds: the buffer is detached or too short for the view. */
    bool isOutOfBounds() const {
        if (buffer_->isDetached()) return true;
        const size_t available = buffer_->byteLength();
        return byteOffset_ > available || (!lengthTracking_ && byteOffset_ + length_ * elementSize_ > available);
    }
    bool isLengthTracking() const { return lengthTracking_; }

    ArrayBufferObject* buffer() const { return buffer_; }
    TypedArrayType type() const { return type_; }

    /** First byte of element 0. Valid for length() elements, until script runs again. */
    uint8_t* data() const { return buffer_->data() + byteOffset_; }

    // Subarray view (same buffer, same prototype)
    TypedArrayObject* subarray(size_t begin, size_t end) const;

private:
    ArrayBufferObject* buffer_;
    size_t byteOffset_;
    size_t length_;
    TypedArrayType type_;
    uint8_t elementSize_;
    bool lengthTracking_;

public:
    // Every cell and value this object holds (the GC traces through it)
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(buffer_);
    }
};

/**
 * @brief ArrayBuffer, DataView, %TypedArray%, the typed array constructors and Atomics
 */
class TypedArrayBuiltin {
public:
    /**
     * Defines ArrayBuffer, DataView, the twelve typed array constructors
     * (which inherit from one %TypedArray%) and Atomics on `global`.
     * `arrayPrototype` gives %TypedArray%.prototype.toString, which is the
     * same function as Array.prototype.toString.
     */
    static void install(Object* global, Object* objectPrototype, Object* arrayPrototype);

    /**
     * new <type>Array(args...) as the spec's TypedArray constructor:
     * (), (length), (typedArray), (iterable or array-like), (buffer, byteOffset?, length?).
     * Throws JSError RangeError/TypeError like the spec. New buffers get
     * `arrayBufferPrototype`.
     */
    static TypedArrayObject* construct(TypedArrayType type, const std::vector<Value>& args,
                                       Object* prototype, Object* arrayBufferPrototype);
};

} // namespace Zepra::Builtins
