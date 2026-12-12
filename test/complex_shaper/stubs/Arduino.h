#pragma once

#include <cstdint>

// Host stand-in for the Arduino ESP object: no heap pressure, except that a
// test can make one getFreeHeap() call report an empty heap, which refuses
// exactly that shaper allocation, or every call while `empty` is set.
// The display tests link this alongside memory_policy's different ESP stub.
// Keep their inline heap accessors distinct even without compiler inlining.
struct ShaperEspHostStub {
  int64_t emptyAtCall = -1;
  int64_t freeHeapCalls = 0;
  bool empty = false;
  uint32_t freeHeap = UINT32_MAX;
  uint32_t maxAlloc = UINT32_MAX;
  uint32_t getFreeHeap() { return freeHeapCalls++ == emptyAtCall || empty ? 0 : freeHeap; }
  uint32_t getMaxAllocHeap() const { return empty ? 0 : maxAlloc; }
};

inline ShaperEspHostStub ESP;

// The clock only moves when a test advances it.
inline unsigned long hostMillis = 0;
inline unsigned long millis() { return hostMillis; }
