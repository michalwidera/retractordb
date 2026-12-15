#pragma once

#include <format>
#include <string>

/// Funkcja humanDuration powinna:
/// - [humanduration.human-duration.1~1] zapisywać czas w sekundach jako `D d H h M min S s`, pomijając wiodące człony równe zeru i zostawiając zawsze sekundy, z ułamkiem uciętym, a wartość niedodatnią jako `0 s`.
///
/// @note Wspolna dla `xqry --horizon` i `xretractor -c --horizon` (#640), zeby oba wydruki horyzontu
///       podawaly czas tak samo.
[[nodiscard]] inline std::string humanDuration(const double seconds) {
  constexpr long long kSecondsPerMinute = 60;
  constexpr long long kMinutesPerHour   = 60;
  constexpr long long kHoursPerDay      = 24;
  constexpr long long kSecondsPerHour   = kSecondsPerMinute * kMinutesPerHour;
  constexpr long long kSecondsPerDay    = kSecondsPerHour * kHoursPerDay;
  const long long rest                  = seconds > 0 ? static_cast<long long>(seconds) : 0LL;
  const long long d                     = rest / kSecondsPerDay;
  const long long h                     = rest / kSecondsPerHour % kHoursPerDay;
  const long long min                   = rest / kSecondsPerMinute % kMinutesPerHour;
  std::string text;
  if (d > 0) text += std::format("{} d ", d);
  if (d > 0 || h > 0) text += std::format("{} h ", h);
  if (d > 0 || h > 0 || min > 0) text += std::format("{} min ", min);
  return text + std::format("{} s", rest % kSecondsPerMinute);
}
