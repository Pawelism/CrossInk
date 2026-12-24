#include <cassert>
#include <cstdint>

#include "lib/hal/ButtonInputBuffer.h"
#include "src/activities/reader/ReaderIdleSchedule.h"
#include "src/util/ButtonShortcutController.h"

int main() {
  using namespace ReaderIdleSchedule;
  // The CPU idle threshold can already have elapsed when a long render finishes.
  assert(limitForPrefetch(1000, 1000, 500) == 250);
  assert(limitForPrefetch(1001, 1000, 50) == 50);
  assert(limitForPrefetch(1249, 1000, 500) == 1);
  assert(limitForPrefetch(1250, 1000, 500) == 500);
  assert(limitForPrefetch(40, 0, 500) == 500);
  assert(limitForPrefetch(20, UINT32_MAX - 29, 500) == 200);

  // Paced idle slice scheduling wakes on time, paces queued renderIdle work to
  // the slice gap, and never spins when an already-due slice was not queued.
  assert(limitForIdleSlice(1050, 1000, 150, false, 500) == 100);
  assert(limitForIdleSlice(1050, 1000, 150, false, 50) == 50);
  assert(limitForIdleSlice(1150, 1000, 150, true, 500) == 150);
  assert(limitForIdleSlice(1150, 1000, 150, true, 50) == 50);
  assert(limitForIdleSlice(1150, 1000, 150, false, 500) == 500);
  assert(limitForIdleSlice(20, UINT32_MAX - 29, 150, false, 500) == 100);

  // PSRAM incremental chapter indexing waits for both post-render dwell and slice gap.
  assert(limitForIdleChapter(1600, 0, 800, 1000, 150, false, 500) == 500);
  assert(limitForIdleChapter(1600, 1000, 800, 1000, 150, false, 500) == 200);
  assert(limitForIdleChapter(1700, 1000, 800, 1680, 150, false, 500) == 130);
  assert(limitForIdleChapter(1820, 1000, 800, 1800, 150, false, 500) == 130);
  assert(limitForIdleChapter(1800, 1000, 800, 1000, 150, true, 500) == 150);
  assert(limitForIdleChapter(1800, 1000, 800, 1000, 150, false, 500) == 500);
  assert(limitForIdleChapter(20, UINT32_MAX - 599, 800, UINT32_MAX - 99, 150, false, 500) == 180);

  // Both the previous turn and the completed paint must get a full dwell.
  assert(autoTurnRemaining(1500, 100, 1400, 5000) == 4900);
  assert(autoTurnRemaining(1500, 1400, 100, 5000) == 4900);
  assert(autoTurnRemaining(6400, 100, 1400, 5000) == 0);
  assert(autoTurnRemaining(20, UINT32_MAX - 99, UINT32_MAX - 29, 100) == 50);

  Prefetch prefetch;
  const Candidate page{1, 7, 42, 123, 2};
  assert(prefetch.ready(page, 1000));
  prefetch.record(page, UINT32_MAX - 999, true);
  assert(!prefetch.ready(page, 999));
  assert(prefetch.ready(page, 1000));
  prefetch.record(page, 1000, true);
  assert(!prefetch.ready(page, 60000));
  assert(prefetch.ready({2, 7, 42, 123, 2}, 1001));
  assert(prefetch.ready({1, 8, 42, 123, 2}, 1001));
  assert(prefetch.ready({1, 7, 43, 123, 2}, 1001));
  assert(prefetch.ready({1, 7, 42, 124, 2}, 1001));
  assert(prefetch.ready({1, 7, 42, 123, 3}, 1001));
  prefetch.record({1, 8, 42, 123, 2}, 1002);
  assert(prefetch.ready(page, 1003));
  prefetch.record(page, 1003);
  assert(!prefetch.ready(page, 60000));

  ButtonShortcutController shortcuts;
  shortcuts.toggleQuickLock(UINT32_MAX - 20, QuickLockTrigger::ShortPower);
  assert(shortcuts.quickLockWaitMs(10, 0, 500) == 500);
  assert(shortcuts.quickLockWaitMs(10, 40, 500) == 9);
  assert(shortcuts.quickLockWaitMs(10, 40, 5) == 5);
  assert(shortcuts.quickLockWaitMs(19, 40, 500) == 0);
  assert(shortcuts.shouldQuickLockSleep(19, 40));

  // A settled release still reports its duration. Only live state can
  // determine whether the user is still holding a button.
  ButtonInputBuffer buttons;
  buttons.reset(0, 0);
  for (uint8_t key : {uint8_t{1}, ButtonInputBuffer::POWER_MASK}) {
    buttons.reset(0, 0);
    buttons.sample(key, 1);
    buttons.sample(key, 10);
    assert(buttons.take(10).state == key);
    buttons.sample(0, 50);
    buttons.sample(0, 65);
    assert(buttons.take(65).released == key);
    const auto idle = buttons.take(1500);
    assert(idle.heldMs > 0 && !idle.state && !buttons.held() && !buttons.pending());
    if (key == ButtonInputBuffer::POWER_MASK) assert(idle.powerHeldMs > 0);
  }
}
