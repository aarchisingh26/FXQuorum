#pragma once

#include "fxquorum/clock/clock.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace fxq {

std::optional<Timestamp> parse_utc(std::string_view text);
std::string format_utc(Timestamp t);

}
