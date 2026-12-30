#ifndef NY_COMPILER_TIME_SUPPORT_HPP
#define NY_COMPILER_TIME_SUPPORT_HPP

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string_view>
#include <thread>

namespace ny::time_support {

// These built-in operations return managed VM values, independent of the
// register width that the general foreign-function ABI would select.
inline constexpr const char *calendar_result_type(std::string_view operation) {
  if (operation == "calendar_fields")
    return "nil::std::core::Result<nil::std::datetime::CalendarFields,text>";
  if (operation == "first_utc_for_local_time")
    return "nil::std::core::Result<nil::std::core::Option<i64>,text>";
  return nullptr;
}

inline std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

// Only differences between readings of this clock are meaningful.
inline std::int64_t monotonic_ms() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void sleep_ms(std::int64_t milliseconds) {
  // Preserve the language's nonpositive-duration no-op. Bound each conversion
  // to the host clock's finer units so even a full-width i64 cannot overflow
  // inside sleep_for before it starts waiting.
  constexpr std::int64_t day_ms = 24LL * 60 * 60 * 1000;
  while (milliseconds > 0) {
    const auto chunk = std::min(milliseconds, day_ms);
    std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
    milliseconds -= chunk;
  }
}

constexpr std::int64_t first_calendar_ms = -62135596800000LL;
constexpr std::int64_t last_calendar_ms = 253402300799999LL;

inline bool calendar_milliseconds(std::int64_t stamp) {
  return stamp >= first_calendar_ms && stamp <= last_calendar_ms;
}

struct CalendarFields {
  std::int64_t year, month, day, weekday;
  std::int64_t hour, minute, second, millisecond;
  std::int64_t utc_offset_seconds;
};

#if defined(__linux__)
inline std::optional<std::tm> calendar_tm(std::int64_t stamp, bool local) {
  if (!calendar_milliseconds(stamp)) return std::nullopt;

  // Floor at a whole second, including instants immediately before 1970.
  const auto seconds = stamp / 1000 - (stamp % 1000 < 0 ? 1 : 0);
  if constexpr (std::numeric_limits<std::time_t>::digits <
                std::numeric_limits<std::int64_t>::digits) {
    if (seconds < static_cast<std::int64_t>(std::numeric_limits<std::time_t>::min()) ||
        seconds > static_cast<std::int64_t>(std::numeric_limits<std::time_t>::max()))
      return std::nullopt;
  }
  if constexpr (!std::numeric_limits<std::time_t>::is_signed) {
    if (seconds < 0) return std::nullopt;
  }
  const auto clock = static_cast<std::time_t>(seconds);
  std::tm fields{};
  const auto *converted = local ? ::localtime_r(&clock, &fields)
                                : ::gmtime_r(&clock, &fields);
  if (!converted || fields.tm_year < -1899 || fields.tm_year > 8099)
    return std::nullopt;
  return fields;
}

inline std::optional<CalendarFields> calendar_fields(std::int64_t stamp, bool local) {
  const auto fields = calendar_tm(stamp, local);
  if (!fields) return std::nullopt;
  return CalendarFields{fields->tm_year + 1900, fields->tm_mon + 1, fields->tm_mday,
                        fields->tm_wday, fields->tm_hour, fields->tm_min, fields->tm_sec,
                        (stamp % 1000 + 1000) % 1000, local ? fields->tm_gmtoff : 0};
}

// Resolve a civil-time tuple encoded as a UTC timestamp. libc can normalize a
// nonexistent local time or choose either side of a fold. Verify every proposed
// instant against the actual local offset and choose the earliest exact match.
inline std::optional<std::int64_t> first_utc_for_local_time(std::int64_t wall) {
  const auto desired = calendar_tm(wall, false);
  if (!desired) return std::nullopt;
  const auto millis = (wall % 1000 + 1000) % 1000;
  std::optional<std::int64_t> first;
  const auto offer = [&](std::int64_t stamp) {
    if (first && stamp >= *first) return;
    const auto local = calendar_tm(stamp, true);
    if (local && stamp + local->tm_gmtoff * 1000LL == wall)
      first = stamp;
  };
  for (const auto is_dst : {-1, 0, 1}) {
    auto civil = *desired;
    civil.tm_isdst = is_dst;
    errno = 0;
    const auto seconds = std::mktime(&civil);
    // -1 also names a valid Unix second, so require the host error as well.
    if (seconds == static_cast<std::time_t>(-1) && errno != 0) continue;
    const auto unix_seconds = static_cast<std::int64_t>(seconds);
    if (unix_seconds < first_calendar_ms / 1000 || unix_seconds > last_calendar_ms / 1000)
      continue;
    offer(unix_seconds * 1000 + millis);
  }

  // A political offset change can repeat a wall time with the same DST flag on
  // both sides. Neighboring offsets also provide candidates for such folds.
  constexpr std::int64_t nearby = 36LL * 3600 * 1000;
  for (const auto sample : std::array<std::int64_t, 3>{wall - nearby, wall, wall + nearby}) {
    if (const auto local = calendar_tm(sample, true))
      offer(wall - local->tm_gmtoff * 1000LL);
  }
  return first;
}
#endif

} // namespace ny::time_support
#endif
