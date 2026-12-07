#pragma once

#include "book_types.hpp"

#include <cstdio>
#include <ctime>
#include <string>
#include <utility>

namespace lob {

// US Eastern DST: 2nd Sunday of March to 1st Sunday of November.
inline int eastern_utc_offset_hours(uint64_t ts_ns) {
  std::time_t sec = static_cast<std::time_t>(ts_ns / kNsPerSec);
  std::tm utc{};
  gmtime_r(&sec, &utc);
  const int mon = utc.tm_mon + 1;
  const int prev_sun = utc.tm_mday - utc.tm_wday;
  if (mon > 3 && mon < 11) return -4;
  if (mon < 3 || mon > 11) return -5;
  if (mon == 3) return (prev_sun >= 8) ? -4 : -5;
  return (prev_sun < 1) ? -4 : -5;
}

// Returns {09:30 ET, 16:00 ET} in epoch nanoseconds for the session date.
inline std::pair<uint64_t, uint64_t> rth_bounds_ns(uint64_t ts_ns) {
  const uint64_t day_start = (ts_ns / kNsPerDay) * kNsPerDay;
  const int offset = eastern_utc_offset_hours(ts_ns);
  const uint64_t open_hr = static_cast<uint64_t>(9 - offset);
  const uint64_t close_hr = static_cast<uint64_t>(16 - offset);
  return {day_start + open_hr * kNsPerHour + kNsPerHour / 2,
          day_start + close_hr * kNsPerHour};
}

inline std::string session_date_str(uint64_t ts_ns) {
  const int offset = eastern_utc_offset_hours(ts_ns);
  const std::time_t et_sec =
      static_cast<std::time_t>(ts_ns / kNsPerSec) + offset * 3600;
  std::tm et{};
  gmtime_r(&et_sec, &et);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", et.tm_year + 1900,
                et.tm_mon + 1, et.tm_mday);
  return std::string(buf);
}

inline std::string format_et_time(uint64_t ts_ns) {
  const int offset = eastern_utc_offset_hours(ts_ns);
  const std::time_t et_sec =
      static_cast<std::time_t>(ts_ns / kNsPerSec) + offset * 3600;
  std::tm et{};
  gmtime_r(&et_sec, &et);
  const uint64_t ms = (ts_ns % kNsPerSec) / kNsPerMs;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03llu ET",
                et.tm_year + 1900, et.tm_mon + 1, et.tm_mday,
                et.tm_hour, et.tm_min, et.tm_sec,
                static_cast<unsigned long long>(ms));
  return std::string(buf);
}

}  // namespace lob
