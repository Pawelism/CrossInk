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

// Wake on time for a paced idle slice. If the slice is already due and nothing
// was queued for the render task this loop, leave waitMs intact instead of spinning.
inline uint32_t limitForIdleSlice(uint32_t now, uint32_t lastIdle, uint32_t sliceGapMs, bool workQueued,
                                  uint32_t waitMs) {
  const uint32_t until = remaining(now, lastIdle, sliceGapMs);
  if (until) return std::min(waitMs, until);
  return workQueued ? std::min(waitMs, sliceGapMs) : waitMs;
}

// Wake on time for PSRAM incremental background chapter indexing / next-chapter
// preparation. Requires both the initial post-render dwell and the inter-slice gap.
inline uint32_t limitForIdleChapter(uint32_t now, uint32_t lastRender, uint32_t startDelayMs, uint32_t lastIdle,
                                    uint32_t sliceGapMs, bool workQueued, uint32_t waitMs) {
  if (!lastRender) return waitMs;
  const uint32_t until = std::max(remaining(now, lastRender, startDelayMs), remaining(now, lastIdle, sliceGapMs));
  if (until) return std::min(waitMs, until);
  return workQueued ? std::min(waitMs, sliceGapMs) : waitMs;
}

struct Candidate {
  int spine;
  int page;
  int font;
  uint32_t layout;
  uint32_t generation;

  bool operator==(const Candidate& other) const {
    return spine == other.spine && page == other.page && font == other.font && layout == other.layout &&
           generation == other.generation;
  }
};

// Fixed storage for the last attempt. One delayed retry allows a transient
// allocation to clear without polling the heap for the whole reading interval.
class Prefetch {
 public:
  bool ready(const Candidate& candidate, uint32_t now) const {
    return !(last == candidate) || (retry && !remaining(now, refusedAt, RETRY_MS));
  }

  void record(const Candidate& candidate, uint32_t now, bool lowMemory = false) {
    retry = lowMemory && !(last == candidate);
    last = candidate;
    refusedAt = now;
  }

 private:
  static constexpr uint32_t RETRY_MS = 2000;
  Candidate last{-1, -1, 0, 0, 0};
  uint32_t refusedAt = 0;
  bool retry = false;
};
}  // namespace ReaderIdleSchedule
