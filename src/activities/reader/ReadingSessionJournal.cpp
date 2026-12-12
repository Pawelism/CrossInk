#include "ReadingSessionJournal.h"

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#ifndef SIMULATOR
#include <Arduino.h>
#include <HalPowerManager.h>
#include <esp_system.h>
#else
#include <random>
#endif
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"
#include "sync/BookSyncFile.h"
#include "sync/SyncFiles.h"
#include "util/StatsStorage.h"

namespace ReadingSessionJournal {
namespace {
constexpr const char* DIRECTORY = "/.crosspoint/reading_sessions";
constexpr uint8_t VERSION = 2;

bool hexId(const char* id) {
  if (strlen(id) != 32) return false;
  for (size_t i = 0; i < 32; ++i)
    if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
  return true;
}
bool valid(const Record& r) {
  return r.id[32] == 0 && r.document[32] == 0 && hexId(r.id) && hexId(r.document) && r.startedAt >= 946684800 &&
         r.endedAt >= r.startedAt && r.seconds >= 10 && r.endedAt - r.startedAt <= 7 * 86400 &&
         r.seconds <= r.endedAt - r.startedAt && r.utcOffsetMinutes >= -720 && r.utcOffsetMinutes <= 840 &&
         r.startProgressPermille >= UNKNOWN_PROGRESS && r.startProgressPermille <= 1000 &&
         r.endProgressPermille >= UNKNOWN_PROGRESS && r.endProgressPermille <= 1000;
}
void pathFor(char* out, size_t capacity, const std::string& directory, const char* id) {
  snprintf(out, capacity, "%s/%s.bin", directory.c_str(), id);
}
uint64_t localSeconds(const ReadingStatsDateTime& t) {
  return 946684800ULL + uint64_t(readingStatsDayIndex(t.date)) * 86400 + t.hour * 3600u + t.minute * 60u + t.second;
}
uint32_t randomWord() {
#ifndef SIMULATOR
  return esp_random();
#else
  static std::random_device random;
  return random();
#endif
}
}  // namespace

bool save(const Record& record) {
  if (!valid(record)) return false;
  const std::string directory = StatsStorage::localPath(DIRECTORY, true);
  if (directory.empty()) return false;
  if (!Storage.exists(directory.c_str()) && !Storage.mkdir(directory.c_str())) {
    LOG_ERR("SessionStats", "Cannot create reading session outbox");
    return false;
  }
  char path[96];
  pathFor(path, sizeof(path), directory, record.id);
  SyncFiles::Writer writer(path);
  // Field-by-field serialization avoids ABI-dependent padding in persisted data.
  return writer.open() && writer.pod(VERSION) && writer.write(record.id, 32) && writer.write(record.document, 32) &&
         writer.pod(record.startedAt) && writer.pod(record.endedAt) && writer.pod(record.seconds) &&
         writer.pod(record.utcOffsetMinutes) && writer.pod(record.startProgressPermille) &&
         writer.pod(record.endProgressPermille) && writer.commit();
}

bool Session::saveRecord(Record& record, const std::string& bookPath) {
#ifndef SIMULATOR
  // Keep CPU at full speed during EPUB MD5 hashing and SD checkpoint writes
  // so idle 10 MHz throttling on ESP32-C3 cannot turn a checkpoint into a stall.
  HalPowerManager::Lock powerLock;
  const unsigned long t0 = millis();
  unsigned long docMs = 0;
#endif
  if (record.document[0] == '\0') {
    if (cachedDocument[0] != '\0' && cachedDocumentBookPath == bookPath) {
      memcpy(record.document, cachedDocument, 33);
    } else {
      const std::string document = BookSyncFile::documentId(bookPath.c_str());
      if (!hexId(document.c_str())) {
        LOG_ERR("SessionStats", "Cannot identify session book");
        return false;
      }
      memcpy(record.document, document.c_str(), 33);
      cachedDocumentBookPath = bookPath;
      memcpy(cachedDocument, document.c_str(), 33);
    }
#ifndef SIMULATOR
    docMs = millis() - t0;
#endif
  }
#ifndef SIMULATOR
  const unsigned long saveStart = millis();
#endif
  if (!save(record)) {
    LOG_ERR("SessionStats", "Cannot save reading session; retaining for retry");
    return false;
  }
#ifndef SIMULATOR
  const unsigned long saveMs = millis() - saveStart;
  const unsigned long totalMs = millis() - t0;
  if (totalMs >= 1500) {
    LOG_INF("SLOW", "journal save tot=%lums doc=%lums save=%lums", totalMs, docMs, saveMs);
  }
#endif
  ++checkpointRevision;
  return true;
}

bool Session::flushDeferred(const uint8_t limit) {
  uint8_t saved = 0;
  while (saved < deferredFlushCount && saved < limit) {
    auto& record = deferredFlushes[saved];
    if (record.seconds >= 10 && !saveRecord(record, deferredFlushBookPath)) break;
    ++saved;
  }
  // Remove only the successful prefix, preserving IDs and order on retry.
  deferredFlushCount -= saved;
  if (saved && deferredFlushCount) {
    memmove(deferredFlushes, deferredFlushes + saved, deferredFlushCount * sizeof(Record));
  }
  if (!deferredFlushCount) deferredFlushBookPath.clear();
  return !deferredFlushCount || saved == limit;
}

bool Session::checkpoint() {
  if (!flushDeferred()) return false;
  if (pending.seconds < 10 || pending.seconds == checkpointSeconds) return true;
  if (!saveRecord(pending, pendingBookPath)) return false;
  checkpointSeconds = pending.seconds;
  return true;
}

bool Session::checkpointIfDue() {
  if (!flushDeferred()) return false;
  return pending.seconds - checkpointSeconds < READING_STATS_CHECKPOINT_SECONDS || checkpoint();
}

bool Session::flush() {
  if (!checkpoint()) return false;
  pending = {};
  pendingBookPath.clear();
  checkpointSeconds = 0;
  return true;
}

bool Session::accept(const char* bookPath, const ReadingStatsDateTime& end, const uint8_t offset,
                     const uint32_t seconds, const bool allowCheckpoint) {
  if (!isValidReadingStatsInterval(intervalStart, end, intervalOffset, offset, seconds)) return true;
  const uint64_t localStart = localSeconds(intervalStart);
  const int16_t minutes = (int(offset) - 48) * 15;
  const uint64_t utcStart = localStart - int64_t(minutes) * 60;
  // Normalize subsecond RTC rounding to measured seconds, never add idle time.
  const uint64_t utcEnd = utcStart + seconds;
  // Allow up to 15 s of page-turn / HALF_REFRESH / chapter-boundary render
  // latency between consecutive pages without splitting the active session.
  if (pending.seconds && (pending.utcOffsetMinutes != minutes || utcStart < pending.endedAt ||
                          utcStart > pending.endedAt + 15 || utcEnd - pending.startedAt > 86400)) {
    if (pending.seconds < 10 || pending.seconds == checkpointSeconds) {
      pending = {};
      pendingBookPath.clear();
      checkpointSeconds = 0;
    } else if (!allowCheckpoint) {
      // Only a book change requires a full drain. At capacity, spill the oldest
      // session and keep the others for the next checkpoint or reader exit.
      if (deferredFlushCount && deferredFlushBookPath != pendingBookPath) {
        if (!flushDeferred()) return false;
      } else if (deferredFlushCount >= SPILL_THRESHOLD) {
        if (!flushDeferred(1) && deferredFlushCount == DEFERRED_FLUSH_CAPACITY) return false;
      }
      if (deferredFlushCount == 0) deferredFlushBookPath = std::move(pendingBookPath);
      deferredFlushes[deferredFlushCount++] = pending;
      pending = {};
      pendingBookPath.clear();
      checkpointSeconds = 0;
    } else {
      if (!flush()) return false;
    }
  }
  if (!pending.seconds) {
    if (!bookPath || !bookPath[0]) {
      LOG_ERR("SessionStats", "Cannot identify session book");
      return false;
    }
    // Defer the SD EPUB MD5 hash (BookSyncFile::documentId) until checkpoint()
    // so the first page turn of a reading session stays off the critical path.
    pendingBookPath = bookPath;
    pending.document[0] = '\0';
    for (size_t i = 0; i < 4; ++i) snprintf(pending.id + i * 8, 9, "%08lx", static_cast<unsigned long>(randomWord()));
    pending.startedAt = utcStart;
    pending.startProgressPermille = intervalProgress;
    pending.utcOffsetMinutes = minutes;
  }
  pending.endProgressPermille = intervalProgress;
  pending.endedAt = utcEnd;
  pending.seconds += seconds;
  return !allowCheckpoint || checkpointIfDue();
}

bool uploadPending(const Upload upload, void* context) {
  const std::string directory = StatsStorage::localPath(DIRECTORY, true);
  if (directory.empty()) return false;
  if (!Storage.exists(directory.c_str())) return true;
  FsFile dir = Storage.open(directory.c_str());
  if (!dir || !dir.isDirectory()) {
    dir.close();
    LOG_ERR("SessionStats", "Cannot open reading session outbox");
    return false;
  }
  bool ok = true;
  // Drain the queue one record at a time; a backlog is not an upload failure.
  for (FsFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
    char name[48]{};
    const bool regular = !file.isDirectory();
    const size_t length = file.getName(name, sizeof(name));
    file.close();
    // Include recoverable .tmp/.bak after an interrupted first write. Any
    // repeated entry keeps its original ID, so even a lost deletion is safe.
    if (!regular || length < 36 || strncmp(name + 32, ".bin", 4) != 0) continue;
    name[32] = 0;
    if (!hexId(name)) continue;
    char path[96];
    pathFor(path, sizeof(path), directory, name);
    if (!Storage.exists(path) && !Storage.exists((std::string(path) + ".bak").c_str()) &&
        !Storage.exists((std::string(path) + ".tmp").c_str()))
      continue;
    Record record;
    bool loaded = false;
    {
      SyncFiles::Reader reader(path);
      uint8_t version = 0;
      loaded = reader.open() != SyncFiles::Reader::Source::None && reader.pod(version) &&
               (version == 1 || version == VERSION) && reader.read(record.id, 32) && reader.read(record.document, 32) &&
               reader.pod(record.startedAt) && reader.pod(record.endedAt) && reader.pod(record.seconds) &&
               reader.pod(record.utcOffsetMinutes) &&
               (version == 1 || (reader.pod(record.startProgressPermille) && reader.pod(record.endProgressPermille))) &&
               reader.atEnd() && valid(record) && strcmp(record.id, name) == 0;
      reader.close();
    }
    if (!loaded) {
      LOG_ERR("SessionStats", "Retaining unreadable session %s", name);
      ok = false;
      continue;
    }
    ReadingStatsDateTime now;
    if (getCurrentLocalDailyReadingDateTime(now) && SETTINGS.clockUtcOffsetQ <= 104) {
      const uint64_t utcNow = localSeconds(now) - int64_t(int(SETTINGS.clockUtcOffsetQ) - 48) * 900;
      if (record.endedAt > utcNow + 300) {
        LOG_ERR("SessionStats", "Retaining future-dated session after clock correction");
        ok = false;
        continue;
      }
    }
    if (!upload(context, record)) {
      ok = false;
      break;
    }
    SyncFiles::removeAll(path);
    if (Storage.exists(path) || Storage.exists((std::string(path) + ".bak").c_str()) ||
        Storage.exists((std::string(path) + ".tmp").c_str())) {
      LOG_ERR("SessionStats", "Cannot remove acknowledged session");
      ok = false;
      break;
    }
  }
  ok = ok && !FsHelpers::directoryIterationFailed(dir);
  dir.close();
  return ok;
}
}  // namespace ReadingSessionJournal
