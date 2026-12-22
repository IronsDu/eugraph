#pragma once

// Portable 128-bit signed integer helpers used by temporal arithmetic.
//
// GCC/Clang provide the native __int128 extension, so Linux and macOS keep
// using it unchanged. MSVC has no __int128; on MSVC we provide a small
// two-limb implementation covering exactly the operations used by the query
// engine (comparison, add/sub/mul, signed division/remainder and casts).

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace eugraph {

#if defined(_MSC_VER) && !defined(__clang__)

class Int128 {
public:
    Int128() noexcept = default;

    template <typename T,
              std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    Int128(T value) noexcept {
        if constexpr (std::is_signed_v<T>) {
            const int64_t signed_value = static_cast<int64_t>(value);
            lo_ = static_cast<uint64_t>(signed_value);
            hi_ = signed_value < 0 ? ~uint64_t{0} : 0;
        } else {
            lo_ = static_cast<uint64_t>(value);
            hi_ = 0;
        }
    }

    template <typename T,
              std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    explicit operator T() const noexcept {
        if constexpr (std::is_signed_v<T>) {
            return static_cast<T>(static_cast<int64_t>(lo_));
        } else {
            return static_cast<T>(lo_);
        }
    }

    friend bool operator==(const Int128& a, const Int128& b) noexcept {
        return a.hi_ == b.hi_ && a.lo_ == b.lo_;
    }
    friend bool operator!=(const Int128& a, const Int128& b) noexcept {
        return !(a == b);
    }
    friend bool operator<(const Int128& a, const Int128& b) noexcept {
        const bool a_negative = (a.hi_ >> 63) != 0;
        const bool b_negative = (b.hi_ >> 63) != 0;
        if (a_negative != b_negative)
            return a_negative;
        if (a.hi_ != b.hi_)
            return a.hi_ < b.hi_;
        return a.lo_ < b.lo_;
    }
    friend bool operator>(const Int128& a, const Int128& b) noexcept {
        return b < a;
    }
    friend bool operator<=(const Int128& a, const Int128& b) noexcept {
        return !(b < a);
    }
    friend bool operator>=(const Int128& a, const Int128& b) noexcept {
        return !(a < b);
    }

    friend Int128 operator-(Int128 value) noexcept {
        const uint64_t lo = ~value.lo_ + 1;
        const uint64_t hi = ~value.hi_ + (lo == 0 ? 1 : 0);
        return fromLimbs(lo, hi);
    }
    friend Int128 operator+(const Int128& a, const Int128& b) noexcept {
        const uint64_t lo = a.lo_ + b.lo_;
        const uint64_t carry = lo < a.lo_ ? 1 : 0;
        const uint64_t hi = a.hi_ + b.hi_ + carry;
        return fromLimbs(lo, hi);
    }
    friend Int128 operator-(const Int128& a, const Int128& b) noexcept {
        return a + (-b);
    }
    friend Int128 operator*(const Int128& a, const Int128& b) noexcept {
        uint64_t low_product = 0;
        const uint64_t high_product = mulHigh(a.lo_, b.lo_, low_product);
        const uint64_t hi = high_product + a.hi_ * b.lo_ + a.lo_ * b.hi_;
        return fromLimbs(low_product, hi);
    }
    // Division and remainder by zero are preconditions (matching native
    // __int128 UB). Debug builds assert in udivmod(); release builds return 0
    // rather than trapping, since every engine caller guarantees a non-zero
    // divisor (range step is validated, remaining divisors are constants).
    friend Int128 operator/(const Int128& a, const Int128& b) noexcept {
        U128 q{};
        U128 r{};
        udivmod(magnitude(a), magnitude(b), q, r);
        Int128 result = fromLimbs(q.lo, q.hi);
        if (isNegative(a) != isNegative(b))
            result = -result;
        return result;
    }
    friend Int128 operator%(const Int128& a, const Int128& b) noexcept {
        U128 q{};
        U128 r{};
        udivmod(magnitude(a), magnitude(b), q, r);
        Int128 result = fromLimbs(r.lo, r.hi);
        if (isNegative(a))
            result = -result;
        return result;
    }

    Int128& operator+=(const Int128& other) noexcept {
        *this = *this + other;
        return *this;
    }
    Int128& operator-=(const Int128& other) noexcept {
        *this = *this - other;
        return *this;
    }

private:
    struct U128 {
        uint64_t lo = 0;
        uint64_t hi = 0;
    };

    Int128(uint64_t lo, uint64_t hi) noexcept : lo_(lo), hi_(hi) {}

    static Int128 fromLimbs(uint64_t lo, uint64_t hi) noexcept {
        return Int128(lo, hi);
    }

    static bool isNegative(const Int128& value) noexcept {
        return (value.hi_ >> 63) != 0;
    }

    static U128 magnitude(const Int128& value) noexcept {
        if (!isNegative(value))
            return U128{value.lo_, value.hi_};
        const uint64_t lo = ~value.lo_ + 1;
        const uint64_t hi = ~value.hi_ + (lo == 0 ? 1 : 0);
        return U128{lo, hi};
    }

    static uint64_t mulHigh(uint64_t a, uint64_t b, uint64_t& low) noexcept {
        const uint64_t a0 = a & 0xffffffffULL;
        const uint64_t a1 = a >> 32;
        const uint64_t b0 = b & 0xffffffffULL;
        const uint64_t b1 = b >> 32;
        const uint64_t p00 = a0 * b0;
        const uint64_t p01 = a0 * b1;
        const uint64_t p10 = a1 * b0;
        const uint64_t p11 = a1 * b1;
        const uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffULL) + (p10 & 0xffffffffULL);
        low = (p00 & 0xffffffffULL) | (mid << 32);
        return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    }

    static int compareUnsigned(const U128& a, const U128& b) noexcept {
        if (a.hi != b.hi)
            return a.hi < b.hi ? -1 : 1;
        if (a.lo != b.lo)
            return a.lo < b.lo ? -1 : 1;
        return 0;
    }

    static U128 subtractUnsigned(const U128& a, const U128& b) noexcept {
        const uint64_t borrow = a.lo < b.lo ? 1 : 0;
        return U128{a.lo - b.lo, a.hi - b.hi - borrow};
    }

    static void shiftLeftOne(U128& value, uint64_t bit) noexcept {
        value.hi = (value.hi << 1) | (value.lo >> 63);
        value.lo = (value.lo << 1) | (bit & 1ULL);
    }

    static void udivmod(U128 numerator, U128 denominator, U128& quotient, U128& remainder) noexcept {
        quotient = U128{};
        remainder = U128{};
        if (denominator.hi == 0 && denominator.lo == 0) {
            assert(false && "Int128 division by zero");
            return;
        }
        for (int bit_index = 127; bit_index >= 0; --bit_index) {
            const uint64_t bit =
                bit_index >= 64 ? ((numerator.hi >> (bit_index - 64)) & 1ULL) : ((numerator.lo >> bit_index) & 1ULL);
            shiftLeftOne(remainder, bit);
            if (compareUnsigned(remainder, denominator) >= 0) {
                remainder = subtractUnsigned(remainder, denominator);
                if (bit_index >= 64)
                    quotient.hi |= 1ULL << (bit_index - 64);
                else
                    quotient.lo |= 1ULL << bit_index;
            }
        }
    }

    uint64_t lo_ = 0;
    uint64_t hi_ = 0;
};

using int128_t = Int128;

#else

using int128_t = __int128;

#endif

} // namespace eugraph
