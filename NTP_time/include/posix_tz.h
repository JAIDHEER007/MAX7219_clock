#pragma once
// Validates POSIX TZ strings (the format of the TZ environment variable,
// IEEE Std 1003.1), e.g. "UTC0", "EST5EDT,M3.2.0,M11.1.0",
// "CET-1CEST,M3.5.0,M10.5.0/3", "<+0530>-5:30".
//
// Grammar:
//   tz     := std offset [ dst [offset] [ ',' rule ',' rule ] ]
//   std/dst:= 3+ letters | '<' 3+ of [A-Za-z0-9+-] '>'
//   offset := [+-] hh [ ':' mm [ ':' ss ] ]           hh 0-24
//   rule   := date [ '/' time ]
//   date   := 'J' n (1-365) | n (0-365) | 'M' m '.' w '.' d   (m 1-12, w 1-5, d 0-6)
//   time   := [+-] hh [ ':' mm [ ':' ss ] ]           hh 0-167
//
// This is pure C++ with no Arduino dependencies, so it can be tested on a PC.

#include <cctype>
#include <cstddef>

namespace posix_tz {
namespace detail {

struct Parser {
  const char* p;

  bool name() {
    if (*p == '<') {
      ++p;
      const char* start = p;
      while (std::isalnum((unsigned char)*p) || *p == '+' || *p == '-') ++p;
      if (p - start < 3 || *p != '>') return false;
      ++p;
      return true;
    }
    const char* start = p;
    while (std::isalpha((unsigned char)*p)) ++p;
    return p - start >= 3;
  }

  bool number(int lo, int hi, int maxDigits) {
    if (!std::isdigit((unsigned char)*p)) return false;
    int value = 0, digits = 0;
    while (std::isdigit((unsigned char)*p)) {
      if (++digits > maxDigits) return false;
      value = value * 10 + (*p - '0');
      ++p;
    }
    return value >= lo && value <= hi;
  }

  bool expect(char c) {
    if (*p != c) return false;
    ++p;
    return true;
  }

  // [+-]hh[:mm[:ss]]
  bool hms(int maxHours) {
    if (*p == '+' || *p == '-') ++p;
    if (!number(0, maxHours, 3)) return false;
    if (*p == ':') {
      ++p;
      if (!number(0, 59, 2)) return false;
      if (*p == ':') {
        ++p;
        if (!number(0, 59, 2)) return false;
      }
    }
    return true;
  }

  bool date() {
    if (*p == 'J') { ++p; return number(1, 365, 3); }
    if (*p == 'M') {
      ++p;
      return number(1, 12, 2) && expect('.') &&
             number(1, 5, 1)  && expect('.') &&
             number(0, 6, 1);
    }
    return number(0, 365, 3);
  }

  bool rule() {
    if (!date()) return false;
    if (*p == '/') { ++p; return hms(167); }
    return true;
  }
};

}  // namespace detail

// Returns true if `tz` is a well-formed POSIX TZ string of at most maxLen chars.
inline bool isValid(const char* tz, size_t maxLen = 64) {
  if (tz == nullptr || *tz == '\0') return false;
  for (size_t len = 0; tz[len] != '\0'; ++len) {
    if (len + 1 > maxLen) return false;
  }

  detail::Parser ps{tz};
  if (!ps.name() || !ps.hms(24)) return false;   // std + offset (required)
  if (*ps.p == '\0') return true;                // e.g. "UTC0"

  if (!ps.name()) return false;                  // dst name
  if (*ps.p != '\0' && *ps.p != ',') {
    if (!ps.hms(24)) return false;               // optional dst offset
  }
  if (*ps.p == '\0') return true;                // e.g. "EST5EDT"

  return ps.expect(',') && ps.rule() &&          // ,start[/time]
         ps.expect(',') && ps.rule() &&          // ,end[/time]
         *ps.p == '\0';
}

}  // namespace posix_tz
