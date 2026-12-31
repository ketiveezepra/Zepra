/**
 * @file output_growth.hpp
 * @brief Lets the caller of a decoder stop it while its output grows.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace Zepra::Compress {

/// Asked with the size the output is about to have, about every 64 KB. False:
/// the decoder stops and returns TooLarge.
using MayGrow = std::function<bool(size_t size)>;

/// Room in `out` for a decoder: `maxOut` bytes more than it has, as far as
/// `mayGrow` lets it
class OutputGrowth {
public:
    OutputGrowth(const std::vector<uint8_t>& out, size_t maxOut, const MayGrow& mayGrow)
        : out_(out), start_(out.size()), maxOut_(maxOut), mayGrow_(mayGrow) {}

    bool room(size_t n) {
        const size_t used = out_.size() - start_;
        if (used > maxOut_ || n > maxOut_ - used) return false;
        const size_t size = out_.size() + n;
        if (size <= granted_ || !mayGrow_) return true;
        if (!mayGrow_(size)) return false;
        granted_ = size + 64 * 1024;
        return true;
    }

private:
    const std::vector<uint8_t>& out_;
    size_t start_;
    size_t maxOut_;
    const MayGrow& mayGrow_;
    size_t granted_ = 0;
};

} // namespace Zepra::Compress
