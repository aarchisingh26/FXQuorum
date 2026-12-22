#include "fxquorum/clock/time_format.hpp"

#include <cstdio>

namespace fxq {

namespace {

bool read_digits(std::string_view s, std::size_t pos, std::size_t count, int& out) {
    if (pos + count > s.size()) {
        return false;
    }
    int value = 0;
    for (std::size_t i = pos; i < pos + count; ++i) {
        char c = s[i];
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10 + (c - '0');
    }
    out = value;
    return true;
}

}

std::optional<Timestamp> parse_utc(std::string_view s) {
    using namespace std::chrono;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sec = 0;
    if (s.size() < 20 || s.size() > 30) {
        return std::nullopt;
    }
    if (!read_digits(s, 0, 4, y) || s[4] != '-' || !read_digits(s, 5, 2, mo) || s[7] != '-' ||
        !read_digits(s, 8, 2, d) || s[10] != 'T' || !read_digits(s, 11, 2, h) || s[13] != ':' ||
        !read_digits(s, 14, 2, mi) || s[16] != ':' || !read_digits(s, 17, 2, sec)) {
        return std::nullopt;
    }
    std::size_t pos = 19;
    std::int64_t frac_ns = 0;
    if (s[pos] == '.') {
        ++pos;
        std::size_t digits = 0;
        std::int64_t scale = 100'000'000;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            if (++digits > 9) {
                return std::nullopt;
            }
            frac_ns += (s[pos] - '0') * scale;
            scale /= 10;
            ++pos;
        }
        if (digits == 0) {
            return std::nullopt;
        }
    }
    if (pos + 1 != s.size() || s[pos] != 'Z') {
        return std::nullopt;
    }
    if (h > 23 || mi > 59 || sec > 59) {
        return std::nullopt;
    }
    year_month_day ymd{year{y}, month{static_cast<unsigned>(mo)}, day{static_cast<unsigned>(d)}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    Timestamp t = sys_days{ymd} + hours{h} + minutes{mi} + seconds{sec};
    return t + Nanos{frac_ns};
}

std::string format_utc(Timestamp t) {
    using namespace std::chrono;
    auto day_point = floor<days>(t);
    year_month_day ymd{day_point};
    hh_mm_ss<Nanos> tod{t - day_point};
    auto ns = tod.subseconds().count();
    char buf[48];
    int n = std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02d",
                          static_cast<int>(ymd.year()), static_cast<unsigned>(ymd.month()),
                          static_cast<unsigned>(ymd.day()), static_cast<int>(tod.hours().count()),
                          static_cast<int>(tod.minutes().count()),
                          static_cast<int>(tod.seconds().count()));
    std::string out(buf, static_cast<std::size_t>(n));
    if (ns % 1'000'000 == 0) {
        std::snprintf(buf, sizeof buf, ".%03lldZ", static_cast<long long>(ns / 1'000'000));
    } else if (ns % 1000 == 0) {
        std::snprintf(buf, sizeof buf, ".%06lldZ", static_cast<long long>(ns / 1000));
    } else {
        std::snprintf(buf, sizeof buf, ".%09lldZ", static_cast<long long>(ns));
    }
    out += buf;
    return out;
}

}
