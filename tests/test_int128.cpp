#include <gtest/gtest.h>

#include "common/types/int128.hpp"

#include <cstdint>
#include <limits>

using eugraph::int128_t;

namespace {

int128_t i64(int64_t value) {
    return static_cast<int128_t>(value);
}

int128_t u64(uint64_t value) {
    return static_cast<int128_t>(value);
}

#define EXPECT_INT128_EQ(a, b) EXPECT_TRUE((a) == (b))

} // namespace

TEST(Int128Test, ConversionsAndOrdering) {
    EXPECT_INT128_EQ(int128_t{}, i64(0));
    EXPECT_EQ(static_cast<int64_t>(i64(-123)), -123);
    EXPECT_EQ(static_cast<int64_t>(i64(0)), 0);
    EXPECT_EQ(static_cast<uint64_t>(i64(-1)), std::numeric_limits<uint64_t>::max());

    EXPECT_TRUE(i64(-1) < i64(0));
    EXPECT_TRUE(i64(0) < i64(1));
    EXPECT_TRUE(i64(std::numeric_limits<int64_t>::min()) < i64(std::numeric_limits<int64_t>::max()));
    EXPECT_TRUE(i64(-1) != i64(1));
    EXPECT_TRUE(i64(5) <= i64(5));
    EXPECT_TRUE(i64(5) >= i64(5));
}

TEST(Int128Test, AdditionSubtractionAndCarryBeyond64Bits) {
    const int64_t max64 = std::numeric_limits<int64_t>::max();
    const int64_t min64 = std::numeric_limits<int64_t>::min();
    EXPECT_EQ(static_cast<int64_t>(i64(max64) + i64(1)), min64);
    EXPECT_EQ(static_cast<int64_t>(i64(min64) - i64(1)), max64);
    EXPECT_INT128_EQ(i64(max64) + i64(1) - i64(1), i64(max64));
    EXPECT_INT128_EQ(i64(min64) - i64(1) + i64(1), i64(min64));

    const int128_t two32 = i64(int64_t{1} << 32);
    const int128_t two64 = two32 * two32;
    EXPECT_TRUE(two64 > i64(max64));
    EXPECT_INT128_EQ(two64 + i64(1) - i64(1), two64);
    EXPECT_INT128_EQ(two64 - i64(1) + i64(1), two64);
    EXPECT_TRUE(two64 - i64(1) < two64);
    EXPECT_TRUE(-two64 < i64(min64));
    EXPECT_INT128_EQ(-(-two64), two64);
    EXPECT_INT128_EQ(two64 + (-two64), i64(0));
}

TEST(Int128Test, MultiplicationDivisionAndRemainderSigns) {
    EXPECT_INT128_EQ(i64(7) / i64(3), i64(2));
    EXPECT_INT128_EQ(i64(7) % i64(3), i64(1));
    EXPECT_INT128_EQ(i64(-7) / i64(3), i64(-2));
    EXPECT_INT128_EQ(i64(-7) % i64(3), i64(-1));
    EXPECT_INT128_EQ(i64(7) / i64(-3), i64(-2));
    EXPECT_INT128_EQ(i64(7) % i64(-3), i64(1));
    EXPECT_INT128_EQ(i64(-7) / i64(-3), i64(2));
    EXPECT_INT128_EQ(i64(-7) % i64(-3), i64(-1));

    const int64_t max64 = std::numeric_limits<int64_t>::max();
    const int64_t min64 = std::numeric_limits<int64_t>::min();
    EXPECT_INT128_EQ(i64(max64) * i64(2), i64(max64) + i64(max64));
    EXPECT_INT128_EQ(i64(min64) * i64(4), -(u64(uint64_t{1} << 63) * i64(4)));
    EXPECT_INT128_EQ(i64(min64) / i64(-1), u64(uint64_t{1} << 63));
    EXPECT_INT128_EQ(i64(min64) % i64(-1), i64(0));
    EXPECT_INT128_EQ(i64(min64) / i64(2), i64(min64 / 2));
    EXPECT_INT128_EQ(i64(min64) % i64(3), i64(min64 % 3));

    const int128_t two32 = i64(int64_t{1} << 32);
    const int128_t two64 = two32 * two32;
    EXPECT_INT128_EQ(two64 / two32, two32);
    EXPECT_INT128_EQ(two64 % two32, i64(0));
    EXPECT_INT128_EQ((two64 - i64(1)) / two32, i64((int64_t{1} << 32) - 1));
    EXPECT_INT128_EQ((two64 - i64(1)) % two32, i64((int64_t{1} << 32) - 1));
    EXPECT_INT128_EQ((-two64) / two32, -two32);
    EXPECT_INT128_EQ((-two64) % two32, i64(0));
    EXPECT_INT128_EQ((-two64) / -two32, two32);
    EXPECT_INT128_EQ((-two64) % -two32, i64(0));
    EXPECT_INT128_EQ((-two64 - i64(1)) / two32, -two32);
    EXPECT_INT128_EQ((-two64 - i64(1)) % two32, i64(-1));

    const int128_t min_product = i64(min64) * i64(min64);
    EXPECT_INT128_EQ(min_product / i64(min64), i64(min64));
    EXPECT_INT128_EQ(min_product % i64(min64), i64(0));
}
