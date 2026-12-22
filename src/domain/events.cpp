#include "fxquorum/domain/events.hpp"

namespace fxq {

std::string_view event_kind(const Event& e) {
    return std::visit(Overloaded{
                          [](const SourceConnected&) { return std::string_view{"connect"}; },
                          [](const SourceDisconnected&) { return std::string_view{"disconnect"}; },
                          [](const QuoteReceived&) { return std::string_view{"quote"}; },
                          [](const QuoteRejected&) { return std::string_view{"quote"}; },
                          [](const RateReceived&) { return std::string_view{"rate"}; },
                          [](const RateRejected&) { return std::string_view{"rate"}; },
                          [](const ExpiryTick&) { return std::string_view{"tick"}; },
                      },
                      e);
}

Timestamp event_received_at(const Event& e) {
    return std::visit(Overloaded{
                          [](const QuoteReceived& q) { return q.quote.received_at; },
                          [](const ExpiryTick& t) { return t.at; },
                          [](const auto& other) { return other.received_at; },
                      },
                      e);
}

}
