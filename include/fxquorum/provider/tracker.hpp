#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace fxq {

struct Candidate {
    Quote quote;
    Timestamp expiry{};
};

struct ProviderPairState {
    ProviderState state = ProviderState::Disconnected;
    std::optional<std::uint64_t> highest_sequence;
    int streak = 0;
    std::optional<Candidate> candidate;
    std::optional<Timestamp> source_highwater;
    std::optional<Timestamp> last_received_at;
    std::optional<Timestamp> last_accepted_at;
    Reason last_reason = Reason::SourceDisconnected;
};

struct SourceSession {
    bool connected = false;
    std::string session_id;
};

struct QuoteResult {
    Outcome outcome = Outcome::Rejected;
    Reason reason = Reason::None;
};

class ProviderTracker {
public:
    explicit ProviderTracker(const Config& config);

    bool connect(SourceIndex source, const std::string& session_id);
    bool disconnect(SourceIndex source, const std::string& session_id);
    QuoteResult on_quote(const Quote& q, Timestamp now);
    QuoteResult on_rejected(const QuoteRejected& r, Timestamp now);
    bool expire(PairIndex pair, Timestamp now);

    const Candidate* eligible(SourceIndex source, PairIndex pair, Timestamp now) const;
    Reason exclusion_reason(SourceIndex source, PairIndex pair, Timestamp now) const;

    const ProviderPairState& state(SourceIndex source, PairIndex pair) const {
        return states_[source][pair];
    }
    const SourceSession& session(SourceIndex source) const { return sessions_[source]; }
    std::size_t pair_count() const { return config_.pairs.size(); }

private:
    ProviderPairState& at(SourceIndex source, PairIndex pair) { return states_[source][pair]; }
    bool active_session(SourceIndex source, const std::string& session_id) const;
    bool expire_one(ProviderPairState& st, Timestamp now);
    QuoteResult invalidate(ProviderPairState& st, Reason reason);
    std::optional<QuoteResult> apply_sequence(ProviderPairState& st, std::uint64_t sequence);

    const Config& config_;
    std::array<SourceSession, kSourceCount> sessions_{};
    std::array<std::vector<ProviderPairState>, kSourceCount> states_;
};

}
