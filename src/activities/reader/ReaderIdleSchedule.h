#pragma once

#include <algorithm>
#include <cstdint>

namespace ReaderIdleSchedule {
constexpr uint32_t PREFETCH_DELAY_MS = 250;

inline uint32_t remaining(uint32_t now, uint32_t started, uint32_t interval) {
  const uint32_t elapsed = now - started;
  return elapsed >= interval ? 0 : interval - elapsed;
}

inline uint32_t autoTurnRemaining(uint32_t now, uint32_t lastTurn, uint32_t lastRender, uint32_t interval) {
  return std::max(remaining(now, lastTurn, interval), remaining(now, lastRender, interval));
}

// A due prefetch has already had its chance this loop. If input or a build
// prevented it, leave the regular wait intact instead of spinning.
inline uint32_t limitForPrefetch(uint32_t now, uint32_t lastRender, uint32_t waitMs) {
  const uint32_t until = remaining(now, lastRender, PREFETCH_DELAY_MS);
  return lastRender && until ? std::min(waitMs, until) : waitMs;
}

}  // namespace ReaderIdleSchedule
