// SPDX-License-Identifier: MIT
// .NET DateTime raw bits, as stored in osession's *_dt_raw fields.
// Bits 0-61 are ticks (100 ns since 0001-01-01); bits 62-63 are the
// DateTimeKind (0 = Unspecified, 1 = Utc, 2 = Local). Raw value 0 means
// "unavailable". Compare and order by ticks(), never by the raw value.
#pragma once

#include <cstdint>

namespace osession::net_datetime {

inline constexpr uint64_t kTicksMask = (uint64_t{1} << 62) - 1;
inline constexpr uint64_t kKindUtc = uint64_t{1} << 62;
// 1970-01-01T00:00:00 in ticks.
inline constexpr uint64_t kUnixEpochTicks = 621355968000000000ULL;
// DateTime.MaxValue (9999-12-31T23:59:59.9999999) in ticks.
inline constexpr uint64_t kMaxTicks = 3155378975999999999ULL;

constexpr uint64_t ticks(uint64_t raw) noexcept { return raw & kTicksMask; }

// Raw bits of a DateTimeKind.Utc value at `ticks`.
constexpr uint64_t utc_raw(uint64_t ticks) noexcept { return kKindUtc | (ticks & kTicksMask); }

// Raw bits of the UTC instant `unix_us` microseconds after the Unix epoch.
constexpr uint64_t utc_raw_from_unix_us(int64_t unix_us) noexcept {
    return utc_raw(kUnixEpochTicks + static_cast<uint64_t>(unix_us) * 10);
}

}  // namespace osession::net_datetime
