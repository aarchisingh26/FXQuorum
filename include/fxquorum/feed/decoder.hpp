#pragma once

#include "fxquorum/config/config.hpp"
#include "fxquorum/domain/events.hpp"

#include <string_view>
#include <variant>

namespace fxq {

struct AdapterReject {
    Reason reason = Reason::MalformedMessage;
};

using QuoteDecodeResult = std::variant<QuoteReceived, QuoteRejected, AdapterReject>;
using RateDecodeResult = std::variant<RateReceived, RateRejected>;

QuoteDecodeResult decode_quote(std::string_view frame, SourceIndex adapter_source,
                               Timestamp received_at, const Config& config);

RateDecodeResult decode_rate_snapshot(std::string_view frame, Timestamp received_at,
                                      const Config& config);

}
