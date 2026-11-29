// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file BigIntAPI.h
 * @brief BigInt Implementation
 * 
 * ECMAScript BigInt based on:
 * - ECMA-262 7.2.13 BigInt
 * 
 * Arbitrary precision integer arithmetic
 */

#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>
#include <stdexcept>
#include <cmath>
#include <cstdlib>
#include <cctype>
#include <sstream>
#include <iomanip>

namespace Zepra::Runtime {

// =============================================================================
// BigInt
// =============================================================================

class BigInt {
public:
    using Digit = uint32_t;
    using DoubleDigit = uint64_t;
    static constexpr int DigitBits = 32;
    static constexpr Digit DigitMax = 0xFFFFFFFF;
    
    BigInt() : negative_(false) { digits_.push_back(0); }
    
    explicit BigInt(int64_t value) {
        negative_ = value < 0;
        // The magnitude as unsigned: -INT64_MIN does not fit an int64_t
        uint64_t magnitude = negative_ ? ~static_cast<uint64_t>(value) + 1 : static_cast<uint64_t>(value);
        if (magnitude == 0) digits_.push_back(0);
        while (magnitude > 0) {
            digits_.push_back(static_cast<Digit>(magnitude & DigitMax));
            magnitude >>= DigitBits;
        }
    }

    static BigInt fromUint64(uint64_t magnitude) {
        BigInt result;
        result.digits_.clear();
        if (magnitude == 0) result.digits_.push_back(0);
        while (magnitude > 0) {
            result.digits_.push_back(static_cast<Digit>(magnitude & DigitMax));
            magnitude >>= DigitBits;
        }
        return result;
    }

    /// The integer a finite, integral double holds exactly
    static BigInt fromDouble(double value) {
        BigInt result;
        if (!(value == value) || value == 0 || std::isinf(value)) return result;
        bool negative = value < 0;
        double magnitude = std::fabs(value);
        int exponent = 0;
        double mantissa = std::frexp(magnitude, &exponent);   // magnitude = mantissa * 2^exponent
        uint64_t bits = static_cast<uint64_t>(std::ldexp(mantissa, 53));
        exponent -= 53;
        result = fromUint64(bits);
        result = exponent >= 0 ? result << exponent : result >> -exponent;
        if (negative) result = result.negate();
        return result;
    }

    /**
     * StringToBigInt (ECMA-262 7.1.14): optional surrounding whitespace, then
     * a decimal integer with an optional sign, or 0x/0o/0b digits; empty
     * text is 0n. False when the text is anything else.
     */
    static bool parse(const std::string& text, BigInt& out) {
        size_t begin = text.find_first_not_of(" \t\n\r\f\v");
        if (begin == std::string::npos) { out = BigInt(); return true; }
        size_t end = text.find_last_not_of(" \t\n\r\f\v") + 1;
        std::string body = text.substr(begin, end - begin);
        int radix = 10;
        bool negative = false;
        if (body.size() > 2 && body[0] == '0' && std::string("xXoObB").find(body[1]) != std::string::npos) {
            char p = static_cast<char>(std::tolower(static_cast<unsigned char>(body[1])));
            radix = p == 'x' ? 16 : p == 'o' ? 8 : 2;
            body = body.substr(2);
        } else if (!body.empty() && (body[0] == '+' || body[0] == '-')) {
            negative = body[0] == '-';
            body = body.substr(1);
        }
        if (body.empty()) return false;
        for (char c : body) {
            int digit = c >= '0' && c <= '9' ? c - '0'
                      : c >= 'a' && c <= 'z' ? c - 'a' + 10
                      : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : 99;
            if (digit >= radix) return false;
        }
        out = BigInt(body, radix);
        if (negative) out = out.negate();
        return true;
    }
    
    explicit BigInt(const std::string& str, int radix = 10) {
        negative_ = false;
        digits_.push_back(0);
        
        size_t start = 0;
        if (!str.empty() && str[0] == '-') {
            negative_ = true;
            start = 1;
        } else if (!str.empty() && str[0] == '+') {
            start = 1;
        }
        
        for (size_t i = start; i < str.length(); ++i) {
            char c = str[i];
            int digit;
            
            if (c >= '0' && c <= '9') {
                digit = c - '0';
            } else if (c >= 'a' && c <= 'z') {
                digit = 10 + (c - 'a');
            } else if (c >= 'A' && c <= 'Z') {
                digit = 10 + (c - 'A');
            } else {
                continue;
            }
            
            if (digit >= radix) {
                throw std::invalid_argument("Invalid digit for radix");
            }
            
            multiplyByDigit(radix);
            addDigit(digit);
        }
        
        normalize();
    }
    
    bool isZero() const {
        return digits_.size() == 1 && digits_[0] == 0;
    }
    
    bool isNegative() const { return negative_ && !isZero(); }
    bool isPositive() const { return !negative_ && !isZero(); }
    
    BigInt negate() const {
        BigInt result = *this;
        if (!result.isZero()) {
            result.negative_ = !result.negative_;
        }
        return result;
    }
    
    BigInt abs() const {
        BigInt result = *this;
        result.negative_ = false;
        return result;
    }
    
    // Arithmetic operations
    BigInt operator+(const BigInt& other) const {
        if (negative_ == other.negative_) {
            BigInt result = addMagnitudes(*this, other);
            result.negative_ = negative_;
            return result;
        }
        
        int cmp = compareMagnitudes(*this, other);
        if (cmp == 0) return BigInt(0);
        
        if (cmp > 0) {
            BigInt result = subtractMagnitudes(*this, other);
            result.negative_ = negative_;
            return result;
        } else {
            BigInt result = subtractMagnitudes(other, *this);
            result.negative_ = other.negative_;
            return result;
        }
    }
    
    BigInt operator-(const BigInt& other) const {
        return *this + other.negate();
    }
    
    BigInt operator*(const BigInt& other) const {
        BigInt result = multiplyMagnitudes(*this, other);
        result.negative_ = negative_ != other.negative_;
        result.normalize();
        return result;
    }
    
    BigInt operator/(const BigInt& other) const {
        if (other.isZero()) {
            throw std::domain_error("Division by zero");
        }
        
        auto [quotient, remainder] = divmod(abs(), other.abs());
        quotient.negative_ = negative_ != other.negative_;
        quotient.normalize();
        return quotient;
    }
    
    BigInt operator%(const BigInt& other) const {
        if (other.isZero()) {
            throw std::domain_error("Division by zero");
        }
        
        auto [quotient, remainder] = divmod(abs(), other.abs());
        remainder.negative_ = negative_;
        remainder.normalize();
        return remainder;
    }
    
    // Bitwise operations
    BigInt operator&(const BigInt& other) const {
        return bitwiseOp(other, [](Digit a, Digit b) { return a & b; });
    }
    
    BigInt operator|(const BigInt& other) const {
        return bitwiseOp(other, [](Digit a, Digit b) { return a | b; });
    }
    
    BigInt operator^(const BigInt& other) const {
        return bitwiseOp(other, [](Digit a, Digit b) { return a ^ b; });
    }
    
    BigInt operator~() const {
        return ((*this) + BigInt(1)).negate();   // -x - 1
    }
    
    BigInt operator<<(int shift) const {
        if (shift < 0) return *this >> (-shift);
        if (shift == 0 || isZero()) return *this;
        
        int digitShift = shift / DigitBits;
        int bitShift = shift % DigitBits;
        
        BigInt result;
        result.negative_ = negative_;
        result.digits_.resize(digits_.size() + digitShift + 1, 0);
        
        Digit carry = 0;
        for (size_t i = 0; i < digits_.size(); ++i) {
            DoubleDigit val = (static_cast<DoubleDigit>(digits_[i]) << bitShift) | carry;
            result.digits_[i + digitShift] = static_cast<Digit>(val);
            carry = static_cast<Digit>(val >> DigitBits);
        }
        
        if (carry) {
            result.digits_[digits_.size() + digitShift] = carry;
        }
        
        result.normalize();
        return result;
    }
    
    BigInt operator>>(int shift) const {
        if (shift < 0) return *this << (-shift);
        if (shift == 0 || isZero()) return *this;
        // Arithmetic shift rounds toward -infinity: -5n >> 1n is -3n
        if (negative_) return ((abs() - BigInt(1)) >> shift).negate() - BigInt(1);
        
        int digitShift = shift / DigitBits;
        int bitShift = shift % DigitBits;
        
        if (digitShift >= static_cast<int>(digits_.size())) {
            return negative_ ? BigInt(-1) : BigInt(0);
        }
        
        BigInt result;
        result.negative_ = negative_;
        result.digits_.resize(digits_.size() - digitShift, 0);
        
        for (size_t i = digitShift; i < digits_.size(); ++i) {
            result.digits_[i - digitShift] = digits_[i] >> bitShift;
            if (bitShift > 0 && i + 1 < digits_.size()) {
                result.digits_[i - digitShift] |= digits_[i + 1] << (DigitBits - bitShift);
            }
        }
        
        result.normalize();
        return result;
    }
    
    // Comparison
    int compare(const BigInt& other) const {
        if (negative_ != other.negative_) {
            return negative_ ? -1 : 1;
        }
        
        int cmp = compareMagnitudes(*this, other);
        return negative_ ? -cmp : cmp;
    }
    
    bool operator==(const BigInt& other) const { return compare(other) == 0; }
    bool operator!=(const BigInt& other) const { return compare(other) != 0; }
    bool operator<(const BigInt& other) const { return compare(other) < 0; }
    bool operator<=(const BigInt& other) const { return compare(other) <= 0; }
    bool operator>(const BigInt& other) const { return compare(other) > 0; }
    bool operator>=(const BigInt& other) const { return compare(other) >= 0; }
    
    // Exponentiation
    BigInt pow(const BigInt& exponent) const {
        if (exponent.isNegative()) {
            throw std::domain_error("Negative exponent");
        }
        
        if (exponent.isZero()) return BigInt(1);
        if (isZero()) return BigInt(0);
        
        BigInt base = *this;
        BigInt exp = exponent;
        BigInt result(1);
        
        while (!exp.isZero()) {
            if (exp.digits_[0] & 1) {
                result = result * base;
            }
            base = base * base;
            exp = exp >> 1;
        }
        
        return result;
    }
    
    // Conversion
    std::string toString(int radix = 10) const {
        if (radix < 2 || radix > 36) {
            throw std::invalid_argument("Radix must be 2-36");
        }
        
        if (isZero()) return "0";
        
        std::string result;
        BigInt temp = abs();
        
        while (!temp.isZero()) {
            auto [quotient, remainder] = divmod(temp, BigInt(radix));
            int digit = remainder.digits_[0];
            
            if (digit < 10) {
                result += ('0' + digit);
            } else {
                result += ('a' + digit - 10);
            }
            
            temp = quotient;
        }
        
        if (negative_) {
            result += '-';
        }
        
        std::reverse(result.begin(), result.end());
        return result;
    }
    
    double toNumber() const {
        if (isZero()) return 0.0;
        if (bitLength() <= 53) {
            double result = 0.0;
            for (size_t i = digits_.size(); i-- > 0;) result = result * 4294967296.0 + digits_[i];
            return negative_ ? -result : result;
        }
        // Correctly rounded (strtod rounds to nearest, ties to even)
        return std::strtod(toString(10).c_str(), nullptr);
    }

    /// The low 64 bits in two's complement (BigInt.asUintN(64, x))
    uint64_t toUint64() const {
        uint64_t magnitude = digits_[0];
        if (digits_.size() > 1) magnitude |= static_cast<uint64_t>(digits_[1]) << 32;
        return negative_ ? ~magnitude + 1 : magnitude;
    }

    /// x modulo 2^bits, as a non-negative value (BigInt.asUintN)
    BigInt asUintN(uint64_t bits) const {
        if (bits == 0) return BigInt();
        BigInt mask = (BigInt(1) << static_cast<int>(bits)) - BigInt(1);
        return *this & mask;
    }

    /// x modulo 2^bits, as a signed value (BigInt.asIntN)
    BigInt asIntN(uint64_t bits) const {
        if (bits == 0) return BigInt();
        BigInt low = asUintN(bits);
        BigInt half = BigInt(1) << static_cast<int>(bits - 1);
        return low >= half ? low - (BigInt(1) << static_cast<int>(bits)) : low;
    }
    
    int64_t toInt64() const {
        if (isZero()) return 0;
        
        int64_t result = 0;
        if (digits_.size() >= 2) {
            result = (static_cast<int64_t>(digits_[1]) << 32) | digits_[0];
        } else {
            result = digits_[0];
        }
        
        return negative_ ? -result : result;
    }
    
    size_t bitLength() const {
        if (isZero()) return 0;
        
        size_t bits = (digits_.size() - 1) * DigitBits;
        Digit top = digits_.back();
        
        while (top) {
            ++bits;
            top >>= 1;
        }
        
        return bits;
    }
    
private:
    void normalize() {
        while (digits_.size() > 1 && digits_.back() == 0) {
            digits_.pop_back();
        }
        if (isZero()) {
            negative_ = false;
        }
    }
    
    void multiplyByDigit(Digit d) {
        DoubleDigit carry = 0;
        for (size_t i = 0; i < digits_.size(); ++i) {
            DoubleDigit prod = static_cast<DoubleDigit>(digits_[i]) * d + carry;
            digits_[i] = static_cast<Digit>(prod);
            carry = prod >> DigitBits;
        }
        if (carry) {
            digits_.push_back(static_cast<Digit>(carry));
        }
    }
    
    void addDigit(Digit d) {
        DoubleDigit carry = d;
        for (size_t i = 0; i < digits_.size() && carry; ++i) {
            DoubleDigit sum = static_cast<DoubleDigit>(digits_[i]) + carry;
            digits_[i] = static_cast<Digit>(sum);
            carry = sum >> DigitBits;
        }
        if (carry) {
            digits_.push_back(static_cast<Digit>(carry));
        }
    }
    
    static int compareMagnitudes(const BigInt& a, const BigInt& b) {
        if (a.digits_.size() != b.digits_.size()) {
            return a.digits_.size() > b.digits_.size() ? 1 : -1;
        }
        
        for (size_t i = a.digits_.size(); i-- > 0;) {
            if (a.digits_[i] != b.digits_[i]) {
                return a.digits_[i] > b.digits_[i] ? 1 : -1;
            }
        }
        
        return 0;
    }
    
    static BigInt addMagnitudes(const BigInt& a, const BigInt& b) {
        BigInt result;
        result.digits_.clear();
        
        size_t maxLen = std::max(a.digits_.size(), b.digits_.size());
        DoubleDigit carry = 0;
        
        for (size_t i = 0; i < maxLen || carry; ++i) {
            DoubleDigit sum = carry;
            if (i < a.digits_.size()) sum += a.digits_[i];
            if (i < b.digits_.size()) sum += b.digits_[i];
            
            result.digits_.push_back(static_cast<Digit>(sum));
            carry = sum >> DigitBits;
        }
        
        return result;
    }
    
    static BigInt subtractMagnitudes(const BigInt& a, const BigInt& b) {
        BigInt result;
        result.digits_.resize(a.digits_.size(), 0);
        
        int64_t borrow = 0;
        for (size_t i = 0; i < a.digits_.size(); ++i) {
            int64_t diff = static_cast<int64_t>(a.digits_[i]) - borrow;
            if (i < b.digits_.size()) diff -= b.digits_[i];
            
            if (diff < 0) {
                diff += static_cast<int64_t>(1) << DigitBits;
                borrow = 1;
            } else {
                borrow = 0;
            }
            
            result.digits_[i] = static_cast<Digit>(diff);
        }
        
        result.normalize();
        return result;
    }
    
    static BigInt multiplyMagnitudes(const BigInt& a, const BigInt& b) {
        BigInt result;
        result.digits_.resize(a.digits_.size() + b.digits_.size(), 0);
        
        for (size_t i = 0; i < a.digits_.size(); ++i) {
            DoubleDigit carry = 0;
            for (size_t j = 0; j < b.digits_.size(); ++j) {
                DoubleDigit prod = static_cast<DoubleDigit>(a.digits_[i]) * b.digits_[j];
                prod += result.digits_[i + j] + carry;
                result.digits_[i + j] = static_cast<Digit>(prod);
                carry = prod >> DigitBits;
            }
            result.digits_[i + b.digits_.size()] += static_cast<Digit>(carry);
        }
        
        result.normalize();
        return result;
    }
    
    // Magnitudes only: quotient and remainder of |dividend| / |divisor|
    static std::pair<BigInt, BigInt> divmod(const BigInt& dividend, const BigInt& divisor) {
        if (divisor.isZero()) {
            throw std::domain_error("Division by zero");
        }
        if (compareMagnitudes(dividend, divisor) < 0) {
            BigInt remainder = dividend;
            remainder.negative_ = false;
            return {BigInt(0), remainder};
        }

        // One-digit divisor: short division
        if (divisor.digits_.size() == 1) {
            BigInt quotient;
            quotient.digits_.assign(dividend.digits_.size(), 0);
            DoubleDigit rem = 0;
            const DoubleDigit d = divisor.digits_[0];
            for (size_t i = dividend.digits_.size(); i-- > 0;) {
                DoubleDigit cur = (rem << DigitBits) | dividend.digits_[i];
                quotient.digits_[i] = static_cast<Digit>(cur / d);
                rem = cur % d;
            }
            quotient.normalize();
            return {quotient, fromUint64(rem)};
        }

        // Binary long division, one bit of the dividend at a time
        BigInt d = divisor;
        d.negative_ = false;
        BigInt quotient;
        quotient.digits_.assign(dividend.digits_.size(), 0);
        BigInt remainder;
        for (size_t bit = dividend.bitLength(); bit-- > 0;) {
            remainder = remainder << 1;
            if ((dividend.digits_[bit / DigitBits] >> (bit % DigitBits)) & 1) remainder.digits_[0] |= 1;
            if (compareMagnitudes(remainder, d) >= 0) {
                remainder = subtractMagnitudes(remainder, d);
                quotient.digits_[bit / DigitBits] |= Digit(1) << (bit % DigitBits);
            }
        }
        quotient.normalize();
        remainder.normalize();
        return {quotient, remainder};
    }

    // Two's complement digits, sign-extended to `length` digits
    std::vector<Digit> twosComplement(size_t length) const {
        std::vector<Digit> out(length, 0);
        for (size_t i = 0; i < digits_.size() && i < length; ++i) out[i] = digits_[i];
        if (negative_ && !isZero()) {
            DoubleDigit carry = 1;
            for (size_t i = 0; i < length; ++i) {
                DoubleDigit v = static_cast<DoubleDigit>(static_cast<Digit>(~out[i])) + carry;
                out[i] = static_cast<Digit>(v);
                carry = v >> DigitBits;
            }
        }
        return out;
    }

    // &, | and ^ on the infinite two's complement forms (ECMA-262 6.1.6.2)
    template<typename Op>
    BigInt bitwiseOp(const BigInt& other, Op op) const {
        size_t length = std::max(digits_.size(), other.digits_.size()) + 1;
        std::vector<Digit> a = twosComplement(length), b = other.twosComplement(length);
        BigInt result;
        result.digits_.assign(length, 0);
        for (size_t i = 0; i < length; ++i) result.digits_[i] = op(a[i], b[i]);
        if (result.digits_.back() & (Digit(1) << (DigitBits - 1))) {
            // Negative: the magnitude is the two's complement of the bits
            DoubleDigit carry = 1;
            for (size_t i = 0; i < length; ++i) {
                DoubleDigit v = static_cast<DoubleDigit>(static_cast<Digit>(~result.digits_[i])) + carry;
                result.digits_[i] = static_cast<Digit>(v);
                carry = v >> DigitBits;
            }
            result.negative_ = true;
        }
        result.normalize();
        return result;
    }

    bool negative_;
    std::vector<Digit> digits_;
};

// =============================================================================
// BigInt Factory
// =============================================================================

inline BigInt createBigInt(int64_t value) {
    return BigInt(value);
}

inline BigInt createBigInt(const std::string& str, int radix = 10) {
    return BigInt(str, radix);
}

} // namespace Zepra::Runtime
