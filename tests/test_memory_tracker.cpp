#include <gtest/gtest.h>

#include "common/types/query_error.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"

#include <memory>

using namespace eugraph;
using namespace eugraph::compute;

namespace {

std::shared_ptr<MemoryTracker> makeProcessTracker(uint64_t limit = 0) {
    return std::make_shared<MemoryTracker>("process", limit);
}

} // namespace

TEST(MemoryTrackerTest, ReservesReleasesAndTracksPeakAcrossHierarchy) {
    auto process = makeProcessTracker();
    auto query = std::make_shared<MemoryTracker>("query", 0, process);
    auto op = std::make_shared<MemoryTracker>("Sort", 0, query);

    MemoryReservation reservation(op.get(), 100);
    EXPECT_EQ(op->used(), 100u);
    EXPECT_EQ(query->used(), 100u);
    EXPECT_EQ(process->used(), 100u);
    EXPECT_EQ(op->used(MemoryClass::OperatorState), 100u);

    reservation.grow(50);
    EXPECT_EQ(op->used(), 150u);
    EXPECT_EQ(op->peak(), 150u);
    EXPECT_EQ(process->peak(), 150u);

    reservation.reset();
    EXPECT_EQ(op->used(), 0u);
    EXPECT_EQ(query->used(), 0u);
    EXPECT_EQ(process->used(), 0u);
    EXPECT_EQ(op->peak(), 150u);
}

TEST(MemoryTrackerTest, FailedReservationLeavesEveryLevelUnchanged) {
    auto process = makeProcessTracker(100);
    auto query = std::make_shared<MemoryTracker>("query", 80, process);
    auto op = std::make_shared<MemoryTracker>("HashJoin", 0, query);

    MemoryReservation reservation(op.get(), 60);
    ASSERT_FALSE(reservation.tryGrow(30)); // query limit 80 would be exceeded
    EXPECT_EQ(reservation.bytes(), 60u);
    EXPECT_EQ(op->used(), 60u);
    EXPECT_EQ(query->used(), 60u);
    EXPECT_EQ(process->used(), 60u);
    EXPECT_EQ(op->limitHits(), 1u);

    // The query limit (80) is stricter than the process limit (100); failure
    // must identify the query-level limiter.
    try {
        reservation.grow(30);
        FAIL() << "expected MemoryLimitExceeded";
    } catch (const QueryException& e) {
        EXPECT_EQ(e.kind(), QueryErrorKind::ExecutionFailed);
        EXPECT_NE(e.message().find("MemoryLimitExceeded"), std::string::npos);
        EXPECT_NE(e.message().find("HashJoin"), std::string::npos);
        EXPECT_NE(e.message().find("query"), std::string::npos);
    }
    EXPECT_EQ(reservation.bytes(), 60u);
}

TEST(MemoryTrackerTest, ParentLimitFailureRollsBackChildReservation) {
    auto process = makeProcessTracker(50);
    auto query = std::make_shared<MemoryTracker>("query", 100, process);
    auto op = std::make_shared<MemoryTracker>("Distinct", 0, query);

    MemoryReservation reservation(op.get(), 40);
    ASSERT_FALSE(reservation.tryGrow(20)); // total 60 > process limit 50
    EXPECT_EQ(reservation.bytes(), 40u);
    EXPECT_EQ(op->used(), 40u);
    EXPECT_EQ(query->used(), 40u);
    EXPECT_EQ(process->used(), 40u);
    EXPECT_EQ(process->limitHits(), 1u);

    reservation.reset();
    EXPECT_EQ(op->used(), 0u);
    EXPECT_EQ(query->used(), 0u);
    EXPECT_EQ(process->used(), 0u);
}

TEST(MemoryTrackerTest, SharedProcessLimitCoversSiblingQueries) {
    auto process = makeProcessTracker(100);
    auto query1 = std::make_shared<MemoryTracker>("query1", 0, process);
    auto query2 = std::make_shared<MemoryTracker>("query2", 0, process);

    MemoryReservation first(query1.get(), 60);
    MemoryReservation second(query2.get(), 30);
    ASSERT_FALSE(second.tryGrow(20)); // 60 + 50 > 100
    EXPECT_EQ(process->used(), 90u);
    EXPECT_EQ(query2->used(), 30u);

    first.reset();
    EXPECT_TRUE(second.tryGrow(20));
    EXPECT_EQ(process->used(), 50u);
    EXPECT_EQ(query2->used(), 50u);
}

TEST(MemoryTrackerTest, ZeroLimitMeansUnlimited) {
    auto root = makeProcessTracker(0);
    auto child = std::make_shared<MemoryTracker>("query", 0, root);
    MemoryReservation reservation(child.get(), 0);
    EXPECT_TRUE(reservation.tryGrow(1'000'000'000'000ull));
    EXPECT_EQ(root->used(), 1'000'000'000'000ull);
}

TEST(MemoryReservationTest, NullTrackerIsNoOp) {
    MemoryReservation reservation(nullptr, 0);
    EXPECT_TRUE(reservation.tryGrow(123));
    EXPECT_EQ(reservation.bytes(), 123u);
}
