#include "fxquorum/domain/reason.hpp"

#include <gtest/gtest.h>
#include <set>
#include <string>

using namespace fxq;

TEST(Reason, NamesAreUniqueAndRoundTrip) {
    std::set<std::string> seen;
    for (std::size_t i = 0; i < kReasonCount; ++i) {
        auto r = static_cast<Reason>(i);
        auto name = std::string(to_string(r));
        EXPECT_TRUE(seen.insert(name).second) << name;
        EXPECT_EQ(reason_from_string(name), r);
    }
    EXPECT_FALSE(reason_from_string("SOMETHING_ELSE"));
}

TEST(Reason, CanonicalSpellings) {
    EXPECT_EQ(to_string(Reason::DuplicateOrOldSequence), "DUPLICATE_OR_OLD_SEQUENCE");
    EXPECT_EQ(to_string(Reason::OutlierRelativeToQuorum), "OUTLIER_RELATIVE_TO_QUORUM");
    EXPECT_EQ(to_string(Reason::InternalError), "INTERNAL_ERROR");
    EXPECT_EQ(to_string(Status::Degraded), "DEGRADED");
    EXPECT_EQ(to_string(ProviderState::Recovering), "RECOVERING");
}
