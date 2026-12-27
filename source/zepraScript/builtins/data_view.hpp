#pragma once

/**
 * @file data_view.hpp
 * @brief JavaScript DataView (ECMA-262 25.3)
 *
 * A view of an ArrayBuffer's bytes that reads and writes numbers of any
 * element type at any byte offset, in either byte order. The script-facing
 * constructor and methods are installed by TypedArrayBuiltin::install.
 */

#include "../config.hpp"
#include "runtime/objects/object.hpp"
#include "runtime/objects/value.hpp"
#include "typed_array.hpp"

namespace Zepra::Builtins {

using Runtime::Value;
using Runtime::Object;

/**
 * @brief JavaScript DataView object
 *
 * Made with a length, the view covers that many bytes and is out of bounds
 * once the buffer is shorter; made length-tracking, it covers the buffer from
 * its offset to the buffer's end, whatever that becomes.
 */
class DataViewObject : public Object {
public:
    DataViewObject(ArrayBufferObject* buffer, size_t byteOffset, size_t byteLength);

    struct LengthTracking {};
    /** A length-tracking view of a resizable buffer. */
    DataViewObject(ArrayBufferObject* buffer, size_t byteOffset, LengthTracking);

    ArrayBufferObject* buffer() const { return buffer_; }
    /** The offset the view was made with, also when it is out of bounds. */
    size_t byteOffset() const { return byteOffset_; }
    /** GetViewByteLength: the bytes the view has now; 0 when out of bounds. */
    size_t byteLength() const {
        const size_t available = buffer_->byteLength();
        if (lengthTracking_) return byteOffset_ > available ? 0 : available - byteOffset_;
        return byteOffset_ + byteLength_ > available ? 0 : byteLength_;
    }

    /** IsViewOutOfBounds: the buffer is detached or too short for the view. */
    bool isOutOfBounds() const {
        if (buffer_->isDetached()) return true;
        const size_t available = buffer_->byteLength();
        return byteOffset_ > available || (!lengthTracking_ && byteOffset_ + byteLength_ > available);
    }
    bool isLengthTracking() const { return lengthTracking_; }

    /** First byte of the view. Valid for byteLength() bytes, until script runs again. */
    uint8_t* data() const { return buffer_->data() + byteOffset_; }

    // Every cell and value this object holds (the GC traces through it)
    void trace(Runtime::Tracer& tracer) const override {
        Object::trace(tracer);
        tracer.cell(buffer_);
    }

private:
    ArrayBufferObject* buffer_;
    size_t byteOffset_;
    size_t byteLength_;
    bool lengthTracking_;
};

} // namespace Zepra::Builtins
