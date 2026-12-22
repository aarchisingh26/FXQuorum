#include "fxquorum/provider/tracker.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace fxq;
using namespace fxq::test;

namespace {

class TrackerTest : public ::testing::Test {
protected:
    ProviderTracker tracker{default_config()};

    QuoteResult send(std::uint64_t seq, std::int64_t ms, std::int64_t bid = 108498,
                     std::int64_t ask = 108502, int generation = 1) {
        return tracker.on_quote(quote(0, seq, ms, bid, ask, 0, generation), at_ms(ms));
    }

    const ProviderPairState& st() const { return tracker.state(0, 0); }

    void recover_from(std::uint64_t first_seq, std::int64_t first_ms) {
        for (std::uint64_t i = 0; i < 3; ++i) {
            ASSERT_EQ(send(first_seq + i, first_ms + static_cast<std::int64_t>(i) * 50).outcome,
                      Outcome::Accepted);
        }
        ASSERT_EQ(st().state, ProviderState::Active);
    }
};

}

TEST_F(TrackerTest, StartsDisconnectedAndRejectsQuotes) {
    EXPECT_EQ(st().state, ProviderState::Disconnected);
    auto r = send(1, 0);
    EXPECT_EQ(r.reason, Reason::InactiveSession);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(0)), Reason::SourceDisconnected);
}

TEST_F(TrackerTest, NeedsThreeContiguousQuotesToBecomeActive) {
    tracker.connect(0, session_for(0));
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(0)), Reason::NoQuote);

    EXPECT_EQ(send(1, 0).outcome, Outcome::Accepted);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(tracker.eligible(0, 0, at_ms(0)), nullptr);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(0)), Reason::SourceRecovering);

    send(2, 50);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    send(3, 100);
    EXPECT_EQ(st().state, ProviderState::Active);
    ASSERT_NE(tracker.eligible(0, 0, at_ms(100)), nullptr);
    EXPECT_EQ(tracker.eligible(0, 0, at_ms(100))->quote.sequence, 3u);
    EXPECT_EQ(st().streak, 3);

    send(4, 150);
    EXPECT_EQ(st().streak, 3);
}

TEST_F(TrackerTest, DuplicateDoesNotRefreshExpiryOrStreak) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    auto expiry = st().candidate->expiry;
    auto r = send(3, 200);
    EXPECT_EQ(r.outcome, Outcome::Ignored);
    EXPECT_EQ(r.reason, Reason::DuplicateOrOldSequence);
    EXPECT_EQ(st().candidate->expiry, expiry);
    EXPECT_EQ(st().highest_sequence, 3u);
    EXPECT_EQ(st().state, ProviderState::Active);
    EXPECT_EQ(send(2, 200).outcome, Outcome::Ignored);
}

TEST_F(TrackerTest, DuplicatesCannotCountTowardRecovery) {
    tracker.connect(0, session_for(0));
    send(1, 0);
    send(1, 10);
    send(1, 20);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(st().streak, 1);
}

TEST_F(TrackerTest, GapInvalidatesAndRequiresFreshStreak) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    auto r = send(5, 150);
    EXPECT_EQ(r.reason, Reason::SequenceGap);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_FALSE(st().candidate);
    EXPECT_EQ(st().highest_sequence, 5u);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(150)), Reason::SequenceGap);

    EXPECT_EQ(send(4, 160).outcome, Outcome::Ignored);
    send(6, 200);
    send(7, 250);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    send(8, 300);
    EXPECT_EQ(st().state, ProviderState::Active);
}

TEST_F(TrackerTest, FirstSequenceMustBeOne) {
    tracker.connect(0, session_for(0));
    auto r = send(7, 0);
    EXPECT_EQ(r.reason, Reason::InvalidInitialSequence);
    EXPECT_EQ(st().highest_sequence, 7u);
    recover_from(8, 50);
}

TEST_F(TrackerTest, OutOfOrderDoesNotRollBack) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    EXPECT_EQ(send(5, 150).reason, Reason::SequenceGap);
    EXPECT_EQ(send(4, 160).reason, Reason::DuplicateOrOldSequence);
    EXPECT_EQ(st().highest_sequence, 5u);
}

TEST_F(TrackerTest, InvalidStructureInvalidatesCandidate) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    EXPECT_EQ(send(4, 150, 108503, 108502).reason, Reason::CrossedMarket);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(st().highest_sequence, 4u);
    EXPECT_EQ(send(5, 200, 100000, 100100).reason, Reason::ExcessiveSpread);
    EXPECT_EQ(send(6, 250, 0, 100100).reason, Reason::InvalidPrice);
    recover_from(7, 300);
}

TEST_F(TrackerTest, TimestampRegressionInvalidates) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    auto q = quote(0, 4, 150, 108498, 108502);
    q.source_time = at_ms(90);
    auto r = tracker.on_quote(q, at_ms(150));
    EXPECT_EQ(r.reason, Reason::SourceTimestampRegression);
    EXPECT_EQ(st().state, ProviderState::Recovering);

    auto same = quote(0, 5, 200, 108498, 108502);
    same.source_time = at_ms(100);
    EXPECT_EQ(tracker.on_quote(same, at_ms(200)).outcome, Outcome::Accepted);
}

TEST_F(TrackerTest, EqualSourceTimestampsAreAllowed) {
    tracker.connect(0, session_for(0));
    auto a = quote(0, 1, 0, 108498, 108502);
    auto b = quote(0, 2, 0, 108498, 108502);
    EXPECT_EQ(tracker.on_quote(a, at_ms(0)).outcome, Outcome::Accepted);
    EXPECT_EQ(tracker.on_quote(b, at_ms(0)).outcome, Outcome::Accepted);
}

TEST_F(TrackerTest, StaleClockFieldsAreRejected) {
    tracker.connect(0, session_for(0));
    auto q = quote(0, 1, 0, 108498, 108502);
    EXPECT_EQ(tracker.on_quote(q, at_ms(101)).reason, Reason::IngressQueueStale);
    auto future = quote(0, 2, 0, 108498, 108502);
    future.source_time = at_ms(51);
    EXPECT_EQ(tracker.on_quote(future, at_ms(0)).reason, Reason::SourceTimestampFuture);
    auto old = quote(0, 3, 0, 108498, 108502);
    old.source_time = at_ms(-300);
    EXPECT_EQ(tracker.on_quote(old, at_ms(0)).reason, Reason::SourceTimestampStale);
}

TEST_F(TrackerTest, ExactExpiryMeansStale) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    EXPECT_NE(tracker.eligible(0, 0, at_ms(349)), nullptr);
    EXPECT_EQ(tracker.eligible(0, 0, at_ms(350)), nullptr);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(350)), Reason::SourceStale);

    EXPECT_FALSE(tracker.expire(0, at_ms(349)));
    EXPECT_TRUE(tracker.expire(0, at_ms(350)));
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(st().streak, 0);
    EXPECT_EQ(st().highest_sequence, 3u);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(350)), Reason::SourceStale);

    send(4, 400);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    send(5, 450);
    send(6, 500);
    EXPECT_EQ(st().state, ProviderState::Active);
}

TEST_F(TrackerTest, PartialStreakCannotSpanSilence) {
    tracker.connect(0, session_for(0));
    send(1, 0);
    send(2, 50);
    send(3, 400);
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_EQ(st().streak, 1);
}

TEST_F(TrackerTest, ReconnectResetsSequenceAndOldSessionIsInert) {
    tracker.connect(0, session_for(0, 1));
    recover_from(1, 0);
    EXPECT_TRUE(tracker.connect(0, session_for(0, 2)));
    EXPECT_EQ(st().state, ProviderState::Recovering);
    EXPECT_FALSE(st().highest_sequence);
    EXPECT_FALSE(st().candidate);

    EXPECT_EQ(send(4, 150, 108498, 108502, 1).reason, Reason::InactiveSession);
    EXPECT_FALSE(tracker.disconnect(0, session_for(0, 1)));
    EXPECT_TRUE(tracker.session(0).connected);

    EXPECT_EQ(send(1, 200, 108498, 108502, 2).outcome, Outcome::Accepted);
    EXPECT_TRUE(tracker.disconnect(0, session_for(0, 2)));
    EXPECT_EQ(st().state, ProviderState::Disconnected);
    EXPECT_FALSE(st().candidate);
    EXPECT_EQ(tracker.exclusion_reason(0, 0, at_ms(200)), Reason::SourceDisconnected);
}

TEST_F(TrackerTest, ReconnectWithSameSessionIsNoOp) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    EXPECT_FALSE(tracker.connect(0, session_for(0)));
    EXPECT_EQ(st().state, ProviderState::Active);
}

TEST_F(TrackerTest, DisconnectAffectsEveryPair) {
    tracker.connect(0, session_for(0));
    tracker.on_quote(quote(0, 1, 0, 134998, 135002, 1), at_ms(0));
    tracker.disconnect(0, session_for(0));
    EXPECT_EQ(tracker.state(0, 1).state, ProviderState::Disconnected);
    EXPECT_FALSE(tracker.state(0, 1).candidate);
}

TEST_F(TrackerTest, PairsAreIndependent) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    EXPECT_EQ(tracker.on_quote(quote(0, 1, 100, 134998, 135002, 1), at_ms(100)).outcome,
              Outcome::Accepted);
    EXPECT_EQ(tracker.on_quote(quote(0, 9, 150, 134998, 135002, 1), at_ms(150)).reason,
              Reason::SequenceGap);
    EXPECT_EQ(st().state, ProviderState::Active);
}

TEST_F(TrackerTest, TypedRejectionsFollowSequenceRules) {
    tracker.connect(0, session_for(0));
    recover_from(1, 0);
    QuoteRejected bad{0, 0, session_for(0), 4, at_ms(150), Reason::InvalidPrice};
    EXPECT_EQ(tracker.on_rejected(bad, at_ms(150)).reason, Reason::InvalidPrice);
    EXPECT_EQ(st().highest_sequence, 4u);
    EXPECT_EQ(st().state, ProviderState::Recovering);

    QuoteRejected dup{0, 0, session_for(0), 4, at_ms(160), Reason::MalformedMessage};
    EXPECT_EQ(tracker.on_rejected(dup, at_ms(160)).outcome, Outcome::Ignored);

    QuoteRejected gap{0, 0, session_for(0), 9, at_ms(170), Reason::MalformedMessage};
    EXPECT_EQ(tracker.on_rejected(gap, at_ms(170)).reason, Reason::SequenceGap);

    QuoteRejected zero{0, 0, session_for(0), 0, at_ms(180), Reason::MalformedMessage};
    EXPECT_EQ(tracker.on_rejected(zero, at_ms(180)).reason, Reason::MalformedMessage);
    EXPECT_EQ(st().highest_sequence, 9u);

    QuoteRejected inactive{0, 0, "old", 10, at_ms(190), Reason::MalformedMessage};
    EXPECT_EQ(tracker.on_rejected(inactive, at_ms(190)).reason, Reason::InactiveSession);
}
