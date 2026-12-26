// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#pragma once

/**
 * @file exact_sum.hpp
 * @brief The sum of doubles, rounded once at the end (Math.sumPrecise)
 */

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Zepra::Builtins {

/**
 * A fixed-point number wide enough for every finite double: digit i counts
 * units of 2^(32 i - 1074). Digits are signed and may exceed 32 bits until
 * carry() runs, so an addition touches three of them.
 */
class ExactSum {
public:
    /** `number` must be finite */
    void add(double number) {
        uint64_t bits;
        std::memcpy(&bits, &number, sizeof(bits));
        const auto exponent = static_cast<unsigned>((bits >> 52) & 0x7FF);
        uint64_t mantissa = bits & ((uint64_t{1} << 52) - 1);
        if (exponent) mantissa |= uint64_t{1} << 52;
        const unsigned position = exponent ? exponent - 1 : 0;
        const unsigned shift = position % 32;
        const uint64_t low = (mantissa & 0xFFFFFFFF) << shift;
        const uint64_t high = (mantissa >> 32) << shift;
        const int64_t sign = bits >> 63 ? -1 : 1;
        int64_t* digit = &digits_[position / 32];
        digit[0] += sign * static_cast<int64_t>(low & 0xFFFFFFFF);
        digit[1] += sign * static_cast<int64_t>((low >> 32) + (high & 0xFFFFFFFF));
        digit[2] += sign * static_cast<int64_t>(high >> 32);
        if (++pending_ == kMaxPending) carry();
    }

    /** The nearest double, ties to even; infinite when out of range. +0 when the sum is zero */
    double round() {
        carry();
        // After carry() only the last digit is signed
        const bool negative = digits_.back() < 0;
        if (negative) {
            for (int64_t& digit : digits_) digit = -digit;
            carry();
        }
        int top = -1;
        for (int i = kDigits - 1; i >= 0 && top < 0; --i) {
            if (digits_[i]) top = i * 32 + 63 - __builtin_clzll(static_cast<uint64_t>(digits_[i]));
        }
        if (top < 0) return 0;
        const int lowest = top > 52 ? top - 52 : 0;
        uint64_t mantissa = 0;
        for (int i = top; i >= lowest; --i) mantissa = mantissa << 1 | bit(i);
        if (lowest > 0 && bit(lowest - 1)) {
            bool above = mantissa & 1;
            for (int i = lowest - 2; i >= 0 && !above; --i) above = bit(i);
            if (above) ++mantissa;
        }
        const double magnitude = std::ldexp(static_cast<double>(mantissa), lowest - 1074);
        return negative ? -magnitude : magnitude;
    }

private:
    static constexpr int kDigits = 70;   // 2^1024 is bit 2098; the rest holds the count
    static constexpr uint32_t kMaxPending = 1u << 28;

    uint64_t bit(int i) const { return static_cast<uint64_t>(digits_[i / 32]) >> (i % 32) & 1; }

    void carry() {
        for (int i = 0; i + 1 < kDigits; ++i) {
            const int64_t over = digits_[i] >> 32;   // floor
            digits_[i] -= over * (int64_t{1} << 32);
            digits_[i + 1] += over;
        }
        pending_ = 0;
    }

    std::array<int64_t, kDigits> digits_{};
    uint32_t pending_ = 0;
};

} // namespace Zepra::Builtins
