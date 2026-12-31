#pragma once

#include "query/optimizer/framework/order_key.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// Cost — plan cost value (Columbia: COST)
//
// Simple wrapper around double. Supports infinity (upper bound
// of -1 means "no bound"). Extensible to multi-dimensional cost
// (CPU, I/O, memory) later.
// ============================================================
class Cost {
public:
    Cost() : value_(0.0) {}
    explicit Cost(double v) : value_(v) {}

    static Cost infinity() {
        return Cost(-1.0);
    }
    bool isInfinity() const {
        return value_ < 0;
    } // -1 is sentinel for infinity

    bool operator<(const Cost& o) const {
        if (isInfinity())
            return false;
        if (o.isInfinity())
            return true;
        return value_ < o.value_;
    }
    bool operator>(const Cost& o) const {
        return o < *this;
    }
    bool operator<=(const Cost& o) const {
        return !(*this > o);
    }
    bool operator>=(const Cost& o) const {
        return !(*this < o);
    }

    Cost operator+(const Cost& o) const {
        if (isInfinity() || o.isInfinity())
            return infinity();
        return Cost(value_ + o.value_);
    }
    Cost& operator+=(const Cost& o) {
        if (isInfinity() || o.isInfinity())
            *this = infinity();
        else
            value_ += o.value_;
        return *this;
    }
    Cost operator-(const Cost& o) const {
        if (isInfinity() || o.isInfinity())
            return infinity();
        return Cost(value_ - o.value_);
    }

    double value() const {
        return value_;
    }

    std::string dump() const;

private:
    double value_;
};

// ============================================================
// PhysProp — required/provided physical properties (Columbia: PHYS_PROP)
//
// Models physical execution properties tracked by Cascades search (currently
// sort order via `OrderKey` lists; extensible to distribution / factorization).
// Property materialization & LateMaterialize boundaries are owned exclusively
// by the SlotId-based `optimizer/extraction/` pipeline.
// ============================================================
class PhysProp {
public:
    // "any" property — no physical requirements
    PhysProp() = default;

    bool isAny() const {
        return order_keys_.empty();
    }

    /// Ordered key list used by the physical-property search. Empty = no order
    /// requirement/provision.
    void setOrder(std::vector<OrderKey> keys) {
        order_keys_ = std::move(keys);
    }
    const std::vector<OrderKey>& order() const {
        return order_keys_;
    }
    bool hasOrder() const {
        return !order_keys_.empty();
    }

    /// Does this PhysProp (as a provider) satisfy `required`?
    /// Provider order must cover the required order prefix.
    bool satisfies(const PhysProp& required) const;

    bool operator==(const PhysProp& o) const {
        return order_keys_ == o.order_keys_;
    }
    bool operator!=(const PhysProp& o) const {
        return !(*this == o);
    }

    std::string dump() const;

private:
    std::vector<OrderKey> order_keys_;
};

// ============================================================
// Context — optimization context (Columbia: CONT)
//
// Pairs a required physical property with an upper cost bound.
// Used to pass optimization requirements down the operator tree.
// ============================================================
class Context {
public:
    Context(PhysProp prop, Cost upper_bound) : prop_(std::move(prop)), upper_bound_(std::move(upper_bound)) {}

    const PhysProp& getPhysProp() const {
        return prop_;
    }
    const Cost& getUpperBound() const {
        return upper_bound_;
    }
    void setUpperBound(Cost ub) {
        upper_bound_ = std::move(ub);
    }
    bool isDone() const {
        return done_;
    }
    void setDone(bool d) {
        done_ = d;
    }

    std::string dump() const;

private:
    PhysProp prop_;
    Cost upper_bound_ = Cost::infinity();
    bool done_ = false;
};

// ============================================================
// Interesting property set — which physical properties are
// "interesting" (i.e., could benefit from specific ordering).
// (Columbia: IntOrdersSet)
// ============================================================
class InterestingProps {
public:
    void add(PhysProp prop) {
        props_.push_back(std::move(prop));
    }
    const std::vector<PhysProp>& props() const {
        return props_;
    }
    bool empty() const {
        return props_.empty();
    }

private:
    std::vector<PhysProp> props_;
};

} // namespace optimizer
} // namespace eugraph
