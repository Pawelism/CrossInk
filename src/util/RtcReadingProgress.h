#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

// Reset-proof RTC_NOINIT storage for mid-chapter EPUB reading progress.
// Survives crashes, watchdog resets, and unexpected restarts without SD or
// flash writes during normal page turns.
// No member initializers: RTC_NOINIT storage must tolerate power-on garbage.
struct RtcReadingProgressSlot {
  static constexpr uint32_t MAGIC = 0x52544350U;  // "RTCP"
  static constexpr uint16_t FLAG_HAS_VISIBLE_TEXT_OFFSET = 1U << 0;

  uint32_t magic;
  uint64_t bookPathHash;
  uint16_t spineIndex;
  uint16_t pageNumber;
  uint16_t pageCount;
  uint16_t flags;
  uint32_t visibleTextOffset;
  uint32_t crc32;

  static uint64_t hashBookPath(const std::string& path) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char ch : path) {
      hash ^= static_cast<uint64_t>(ch);
      hash *= 1099511628211ULL;
    }
    return hash;
  }

  static uint32_t crc32Bytes(const uint8_t* data, const size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
      crc ^= data[i];
      for (int bit = 0; bit < 8; ++bit) {
        crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
      }
    }
    return ~crc;
  }

  uint32_t computeChecksum() const {
    uint8_t buf[24];
    const auto put32 = [&](const size_t off, const uint32_t v) {
      buf[off] = static_cast<uint8_t>(v & 0xFFU);
      buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
      buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
      buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
    };
    const auto put16 = [&](const size_t off, const uint16_t v) {
      buf[off] = static_cast<uint8_t>(v & 0xFFU);
      buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    };
    put32(0, magic);
    put32(4, static_cast<uint32_t>(bookPathHash & 0xFFFFFFFFU));
    put32(8, static_cast<uint32_t>(bookPathHash >> 32));
    put16(12, spineIndex);
    put16(14, pageNumber);
    put16(16, pageCount);
    put16(18, flags);
    put32(20, visibleTextOffset);
    return crc32Bytes(buf, sizeof(buf));
  }

  void clear() {
    magic = 0;
    bookPathHash = 0;
    spineIndex = 0;
    pageNumber = 0;
    pageCount = 0;
    flags = 0;
    visibleTextOffset = 0;
    crc32 = 0;
  }

  void store(const std::string& bookPath, const uint16_t spine, const uint16_t page, const uint16_t count,
             const std::optional<uint32_t> visibleOffset) {
    // Clear magic first so a reset mid-write cannot leave a valid header.
    magic = 0;
    bookPathHash = hashBookPath(bookPath);
    spineIndex = spine;
    pageNumber = page;
    pageCount = count;
    flags = visibleOffset.has_value() ? FLAG_HAS_VISIBLE_TEXT_OFFSET : 0;
    visibleTextOffset = visibleOffset.value_or(0);
    magic = MAGIC;
    crc32 = computeChecksum();
  }

  bool isValid() const {
    if (magic != MAGIC || pageCount == 0 || pageNumber >= pageCount) return false;
    return crc32 == computeChecksum();
  }

  bool matchesBook(const std::string& bookPath) const {
    return isValid() && !bookPath.empty() && bookPathHash == hashBookPath(bookPath);
  }

  std::optional<uint32_t> optionalVisibleTextOffset() const {
    if ((flags & FLAG_HAS_VISIBLE_TEXT_OFFSET) != 0) return visibleTextOffset;
    return std::nullopt;
  }
};

struct RecoveredRtcReadingProgress {
  uint16_t spineIndex = 0;
  uint16_t pageNumber = 0;
  uint16_t pageCount = 0;
  std::optional<uint32_t> visibleTextOffset;
};

// Backed by RTC_NOINIT_ATTR storage in main.cpp.
void recordRtcReadingProgress(const std::string& bookPath, uint16_t spineIndex, uint16_t pageNumber, uint16_t pageCount,
                              std::optional<uint32_t> visibleTextOffset);
void clearRtcReadingProgress();
bool consumeRecoveredRtcReadingProgress(const std::string& bookPath, RecoveredRtcReadingProgress& out);
