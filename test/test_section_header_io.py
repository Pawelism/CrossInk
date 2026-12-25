"""Run with python3 test/test_section_header_io.py (requires a host C++ compiler)."""

from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
header_src = (ROOT / "lib/Epub/Epub/Section.h").read_text(encoding="utf-8")
cpp_src = (ROOT / "lib/Epub/Epub/Section.cpp").read_text(encoding="utf-8")
render_spec_src = (ROOT / "lib/Epub/Epub/ReaderRenderSpec.h").read_text(encoding="utf-8")


def extract_between(text: str, start_marker: str, end_marker: str) -> str:
    _, rest = text.split(start_marker, 1)
    body, _ = rest.split(end_marker, 1)
    return start_marker + body


def extract_method(text: str, signature: str) -> str:
    idx = text.index(signature)
    brace = text.index("{", idx)
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[idx : i + 1]
    raise RuntimeError(f"Unclosed method: {signature}")


anon_helpers = extract_between(cpp_src, "constexpr uint8_t SECTION_FILE_VERSION =", "}  // namespace")
on_disk_struct = extract_between(header_src, "  struct OnDiskHeaderTail {", "  bool finalizeBuild();")

methods = [
    extract_method(cpp_src, "void Section::writeSectionFileHeader(const ReaderRenderSpec& spec)"),
    extract_method(cpp_src, "bool Section::loadSectionFile(const ReaderRenderSpec& spec)"),
    extract_method(cpp_src, "bool Section::clearCache() const"),
    extract_method(cpp_src, "std::unique_ptr<Page> Section::loadPageAt(const int page) const"),
    extract_method(cpp_src, "std::optional<uint16_t> Section::getCachedPageCount() const"),
    extract_method(cpp_src, "bool Section::openAnchorMap(HalFile& f, uint16_t& count) const"),
    extract_method(cpp_src, "std::optional<uint16_t> Section::getPageForParagraphIndex(const uint16_t pIndex) const"),
    extract_method(cpp_src, "std::optional<uint16_t> Section::getParagraphIndexForPage(const uint16_t page) const"),
    extract_method(cpp_src, "std::optional<uint16_t> Section::getPageForListItemIndex(const uint16_t liIndex) const"),
    extract_method(cpp_src, "std::optional<uint32_t> Section::getVisibleTextOffsetForPage(const uint16_t page) const"),
    extract_method(
        cpp_src,
        "std::optional<uint16_t> Section::getPageForVisibleTextOffset(const uint32_t offset,",
    ),
]

harness = (
    r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#define LOG_ERR(...) do {} while (0)
#define LOG_DBG(...) do {} while (0)
#define LOG_INF(...) do {} while (0)

"""
    + render_spec_src.replace("#pragma once", "")
    + r"""

struct IoCounters {
  int opens = 0;
  int seeks = 0;
  int reads = 0;
  int writes = 0;
  std::vector<size_t> seekOffsets;
  void reset() {
    opens = 0;
    seeks = 0;
    reads = 0;
    writes = 0;
    seekOffsets.clear();
  }
} gIo;

struct HalFile {
  std::vector<uint8_t>* data = nullptr;
  size_t pos = 0;
  bool writable = false;
  bool open = false;

  explicit operator bool() const { return open && data != nullptr; }
  void close() { open = false; data = nullptr; pos = 0; }
  size_t size() const { return data ? data->size() : 0; }
  size_t position() const { return pos; }

  bool seek(size_t target) {
    if (!open || !data) return false;
    gIo.seeks++;
    gIo.seekOffsets.push_back(target);
    pos = target;
    return true;
  }

  int read(void* buf, size_t count) {
    if (!open || !data) return -1;
    gIo.reads++;
    if (pos >= data->size()) return 0;
    const size_t avail = data->size() - pos;
    const size_t n = std::min(avail, count);
    std::memcpy(buf, data->data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }

  size_t write(const uint8_t* buf, size_t count) {
    if (!open || !data || !writable) return 0;
    gIo.writes++;
    if (pos + count > data->size()) data->resize(pos + count);
    std::memcpy(data->data() + pos, buf, count);
    pos += count;
    return count;
  }
};

namespace serialization {
template <typename T>
void writePod(HalFile& file, const T& value) {
  file.write(reinterpret_cast<const uint8_t*>(&value), sizeof(T));
}
template <typename T>
void readPod(HalFile& file, T& value) {
  file.read(reinterpret_cast<uint8_t*>(&value), sizeof(T));
}
template <typename T>
bool tryReadPod(HalFile& file, T& value) {
  return file.read(reinterpret_cast<uint8_t*>(&value), sizeof(T)) == static_cast<int>(sizeof(T));
}
}  // namespace serialization

struct FakeStorage {
  std::map<std::string, std::vector<uint8_t>> files;

  bool exists(const char* path) const { return files.count(path) > 0; }
  bool remove(const char* path) { return files.erase(path) > 0; }
  bool openFileForRead(const char*, const std::string& path, HalFile& out) {
    auto it = files.find(path);
    if (it == files.end()) return false;
    gIo.opens++;
    out.data = &it->second;
    out.pos = 0;
    out.writable = false;
    out.open = true;
    return true;
  }
  bool openFileForWrite(const char*, const std::string& path, HalFile& out) {
    gIo.opens++;
    auto& buf = files[path];
    buf.clear();
    out.data = &buf;
    out.pos = 0;
    out.writable = true;
    out.open = true;
    return true;
  }
} Storage;

struct Page {
  uint32_t pageMarker = 0;
  uint32_t visibleTextOffset = 0;
  static std::unique_ptr<Page> deserialize(HalFile& f) {
    uint32_t marker = 0;
    if (!serialization::tryReadPod(f, marker)) return nullptr;
    auto p = std::make_unique<Page>();
    p->pageMarker = marker;
    return p;
  }
};

namespace {
"""
    + anon_helpers
    + r"""
}  // namespace

struct Section {
  std::string filePath;
  HalFile file;
  struct PageLutEntry {
    uint32_t fileOffset;
    uint16_t paragraphIndex;
    uint16_t listItemIndex;
    uint32_t visibleTextOffset;
  };
  struct BuildContext {
    std::deque<PageLutEntry> lut;
  };
  std::unique_ptr<BuildContext> build_;
  bool partial_ = false;
  uint16_t partialPageCount_ = 0;
  uint32_t partialBytesConsumed_ = 0;
  uint32_t partialTotalBytes_ = 0;
"""
    + on_disk_struct
    + r"""
  uint16_t pageCount = 0;
  std::string binTmpPath() const { return filePath + ".part"; }
  void writeSectionFileHeader(const ReaderRenderSpec& spec);
  bool loadSectionFile(const ReaderRenderSpec& spec);
  bool clearCache() const;
  std::unique_ptr<Page> loadPageAt(int page) const;
  std::optional<uint16_t> getCachedPageCount() const;
  bool openAnchorMap(HalFile& f, uint16_t& count) const;
  std::optional<uint16_t> getPageForParagraphIndex(uint16_t pIndex) const;
  std::optional<uint16_t> getParagraphIndexForPage(uint16_t page) const;
  std::optional<uint16_t> getPageForListItemIndex(uint16_t liIndex) const;
  std::optional<uint32_t> getVisibleTextOffsetForPage(uint16_t page) const;
  std::optional<uint16_t> getPageForVisibleTextOffset(uint32_t offset, bool preferFirstAtOffset = false) const;
};

"""
    + "\n\n".join(methods)
    + r"""

static void buildSyntheticSectionFile(const std::string& path, const ReaderRenderSpec& spec, uint8_t version,
                                      uint16_t numPages, uint32_t pageMarkerBase, uint32_t visBase,
                                      bool appendPartialTrailer) {
  Section writer;
  writer.filePath = path;
  assert(Storage.openFileForWrite("SCT", path, writer.file));
  writer.writeSectionFileHeader(spec);
  assert(writer.file.position() == HEADER_SIZE);

  std::vector<uint32_t> pageOffsets;
  for (uint16_t i = 0; i < numPages; ++i) {
    pageOffsets.push_back(static_cast<uint32_t>(writer.file.position()));
    serialization::writePod(writer.file, pageMarkerBase + i);
  }
  const uint32_t lutOffset = static_cast<uint32_t>(writer.file.position());
  for (uint32_t off : pageOffsets) serialization::writePod(writer.file, off);

  const uint32_t anchorMapOffset = static_cast<uint32_t>(writer.file.position());
  const uint16_t anchorCount = 2;
  serialization::writePod(writer.file, anchorCount);

  const uint32_t paragraphLutOffset = static_cast<uint32_t>(writer.file.position());
  serialization::writePod(writer.file, numPages);
  for (uint16_t i = 0; i < numPages; ++i) {
    serialization::writePod(writer.file, static_cast<uint16_t>(i * 3));
  }

  const uint32_t liLutOffset = static_cast<uint32_t>(writer.file.position());
  for (uint16_t i = 0; i < numPages; ++i) {
    serialization::writePod(writer.file, static_cast<uint16_t>(i * 5));
  }

  const uint32_t visibleLutOffset = static_cast<uint32_t>(writer.file.position());
  for (uint16_t i = 0; i < numPages; ++i) {
    serialization::writePod(writer.file, visBase + i * 100U);
  }

  if (appendPartialTrailer) {
    serialization::writePod(writer.file, static_cast<uint32_t>(1234));
    serialization::writePod(writer.file, static_cast<uint32_t>(5678));
  }

  const SectionHeaderTail tail{numPages, lutOffset, anchorMapOffset, paragraphLutOffset, liLutOffset, visibleLutOffset};
  uint8_t tailBuf[HEADER_TAIL_SIZE] = {};
  packSectionHeaderTail(tailBuf, tail);
  assert(writer.file.seek(HEADER_TAIL_OFFSET));
  assert(writer.file.write(tailBuf, sizeof(tailBuf)) == sizeof(tailBuf));
  assert(writer.file.seek(0));
  serialization::writePod(writer.file, version);
  writer.file.close();
}

int main() {
  ReaderRenderSpec spec;
  spec.fontId = 7;
  spec.lineCompression = 1.15f;
  spec.extraParagraphSpacing = true;
  spec.paragraphIndentSpaces = 2;
  spec.paragraphAlignment = 1;
  spec.viewportWidth = 480;
  spec.viewportHeight = 800;
  spec.hyphenationEnabled = true;
  spec.embeddedStyle = true;
  spec.imageRendering = 1;
  spec.focusReadingEnabled = false;
  spec.characterSpacing = -1;
  spec.wordSpacingPercent = 105;
  spec.publisherFonts = PublisherFonts::Accents;

  const std::string path = "/book/sections/0.bin";
  buildSyntheticSectionFile(path, spec, SECTION_FILE_VERSION, 4, 1000, 500, false);

  // 1. loadSectionFile reads the full header in 1 read and 0 seeks.
  Section loaded;
  loaded.filePath = path;
  gIo.reset();
  assert(loaded.loadSectionFile(spec));
  assert(loaded.pageCount == 4);
  assert(!loaded.partial_);
  assert(loaded.hasOnDiskHeaderTail_);
  assert(gIo.reads == 1);
  assert(gIo.seeks == 0);

  // 2. loadPageAt on a loaded Section skips sector 0 completely (3 seeks total, none in header).
  gIo.reset();
  auto page2 = loaded.loadPageAt(2);
  assert(page2 != nullptr);
  assert(page2->pageMarker == 1002);
  assert(page2->visibleTextOffset == 700);
  assert(gIo.seeks == 3);
  for (size_t off : gIo.seekOffsets) {
    assert(off >= HEADER_SIZE);
  }

  // 3. loadPageAt on a fresh Section (cold cache) reads header tail once and never bounces back to header.
  Section cold;
  cold.filePath = path;
  gIo.reset();
  auto coldPage2 = cold.loadPageAt(2);
  assert(coldPage2 != nullptr);
  assert(coldPage2->pageMarker == 1002);
  assert(coldPage2->visibleTextOffset == 700);
  assert(gIo.seeks == 4);
  int headerSeeks = 0;
  for (size_t off : gIo.seekOffsets) {
    if (off < HEADER_SIZE) headerSeeks++;
  }
  assert(headerSeeks == 1);

  // 4. getCachedPageCount reads header in 1 read and 0 seeks.
  gIo.reset();
  assert(cold.getCachedPageCount() == 4);
  assert(gIo.reads == 1);
  assert(gIo.seeks == 0);

  // 5. getPageForListItemIndex on cold Section reads header tail once (no backward header seek).
  gIo.reset();
  assert(cold.getPageForListItemIndex(10) == 2);
  headerSeeks = 0;
  for (size_t off : gIo.seekOffsets) {
    if (off < HEADER_SIZE) headerSeeks++;
  }
  assert(headerSeeks == 1);

  // 6. getVisibleTextOffsetForPage & getPageForVisibleTextOffset:
  //    loaded Section does 0 header reads/seeks; cold Section does 1 header read and 0 header seeks.
  gIo.reset();
  assert(loaded.getVisibleTextOffsetForPage(3) == 800U);
  for (size_t off : gIo.seekOffsets) assert(off >= HEADER_SIZE);
  gIo.reset();
  assert(loaded.getPageForVisibleTextOffset(650) == 1);
  for (size_t off : gIo.seekOffsets) assert(off >= HEADER_SIZE);

  gIo.reset();
  assert(cold.getVisibleTextOffsetForPage(3) == 800U);
  for (size_t off : gIo.seekOffsets) assert(off >= HEADER_SIZE);
  gIo.reset();
  assert(cold.getPageForVisibleTextOffset(650) == 1);
  for (size_t off : gIo.seekOffsets) assert(off >= HEADER_SIZE);

  // 7. clearCache invalidates cached header offsets so a rebuilt file is read cleanly.
  assert(loaded.clearCache());
  assert(!loaded.hasOnDiskHeaderTail_);
  buildSyntheticSectionFile(path, spec, SECTION_FILE_VERSION, 5, 2000, 9000, false);
  auto rebuiltPage4 = loaded.loadPageAt(4);
  assert(rebuiltPage4 != nullptr);
  assert(rebuiltPage4->pageMarker == 2004);
  assert(rebuiltPage4->visibleTextOffset == 9400);

  // 8. Partial section file loads header + trailer in 2 reads and 1 seek (no extra header seeks).
  const std::string partialPath = "/book/sections/1.bin";
  buildSyntheticSectionFile(partialPath, spec, SECTION_FILE_PARTIAL_VERSION, 3, 3000, 100, true);
  Section partialSec;
  partialSec.filePath = partialPath;
  gIo.reset();
  assert(partialSec.loadSectionFile(spec));
  assert(partialSec.partial_);
  assert(partialSec.pageCount == 3);
  assert(partialSec.partialBytesConsumed_ == 1234);
  assert(partialSec.partialTotalBytes_ == 5678);
  assert(gIo.reads == 2);
  assert(gIo.seeks == 1);
  assert(!partialSec.getCachedPageCount().has_value());
  assert(!partialSec.getPageForVisibleTextOffset(9999).has_value());

  // 9. Truncated / mismatched section files are rejected safely without crashing.
  Storage.files["/book/sections/trunc.bin"] = {SECTION_FILE_VERSION, 1, 2};
  Section trunc;
  trunc.filePath = "/book/sections/trunc.bin";
  assert(!trunc.loadSectionFile(spec));
  assert(!trunc.hasOnDiskHeaderTail_);
  assert(!Storage.exists("/book/sections/trunc.bin"));

  return 0;
}
"""
)

compiler = os.environ.get("CXX", "c++")
with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "section_header_io.cpp"
    exe = Path(tmp) / "section_header_io"
    cpp.write_text(harness, encoding="utf-8")
    subprocess.run([compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
