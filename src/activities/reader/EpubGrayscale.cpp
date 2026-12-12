#include "EpubGrayscale.h"

#include <Arduino.h>
#include <Epub/Page.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryBudget.h>

#include <algorithm>
#include <cstring>

namespace EpubGrayscale {

HeapByteBuffer allocateScratch(const int widthBytes, const int height, size_t& size, bool& inPsram) {
  size = 0;
  inPsram = false;
  if (widthBytes <= 0 || height <= 0) return {};

  const size_t stripBytes = static_cast<size_t>(widthBytes) * std::min(height, GRAYSCALE_STRIP_ROWS);
  const size_t planeBytes = static_cast<size_t>(widthBytes) * height;
  if (psramHeapAvailable()) {
    // One runtime-sized mask (52,992 bytes on Eego), reused for both gray
    // planes. Too large for the task stack; never request this from internal RAM.
    constexpr size_t PSRAM_RESERVE = 128 * 1024;
    const auto psram = byteHeapSnapshot(MemoryPool::Psram);
    const bool fullPlaneFits =
        psram.free >= planeBytes && psram.free - planeBytes >= PSRAM_RESERVE && psram.largest >= planeBytes;
    if (fullPlaneFits) {
      auto buffer = makePsramByteBufferNoThrow(planeBytes);
      if (buffer) {
        size = planeBytes;
        inPsram = true;
        LOG_DBG("EPS", "Grayscale scratch: retained PSRAM plane bytes=%u free=%u max=%u",
                static_cast<unsigned>(planeBytes), static_cast<unsigned>(psram.free),
                static_cast<unsigned>(psram.largest));
        return buffer;
      }
      LOG_ERR("EPS", "OOM: PSRAM grayscale plane (%u bytes); trying strip", static_cast<unsigned>(planeBytes));
    } else {
      LOG_DBG("EPS", "Grayscale scratch: using strip; PSRAM plane need=%u reserve=%u free=%u max=%u",
              static_cast<unsigned>(planeBytes), static_cast<unsigned>(PSRAM_RESERVE),
              static_cast<unsigned>(psram.free), static_cast<unsigned>(psram.largest));
    }
    auto buffer = makePsramByteBufferNoThrow(stripBytes);
    if (buffer) {
      size = stripBytes;
      inPsram = true;
      LOG_DBG("EPS", "Grayscale scratch: allocated PSRAM strip bytes=%u", static_cast<unsigned>(stripBytes));
      return buffer;
    }
    LOG_ERR("EPS", "OOM: PSRAM grayscale strip (%u bytes); trying default heap", static_cast<unsigned>(stripBytes));
  }
  auto buffer = makeHeapByteBufferNoThrow(stripBytes);
  if (buffer) {
    size = stripBytes;
#if defined(ENABLE_SERIAL_LOG) && defined(LOG_LEVEL) && LOG_LEVEL >= 2
    const auto internal = MemoryBudget::snapshot();
    LOG_DBG("EPS", "Grayscale scratch: allocated default-heap strip bytes=%u free=%u max=%u",
            static_cast<unsigned>(stripBytes), internal.freeHeap, internal.maxAllocHeap);
#endif
  } else {
    const auto internal = MemoryBudget::snapshot();
    LOG_ERR("EPS", "OOM: grayscale strip (%u bytes, free=%u max=%u); falling back to BW snapshot",
            static_cast<unsigned>(stripBytes), internal.freeHeap, internal.maxAllocHeap);
  }
  return buffer;
}

bool runAbsoluteImageGrayscalePass(GfxRenderer& renderer, const Page& page, const int fontId, const int marginLeft,
                                   const int marginTop, uint8_t* lsb, uint8_t* msb, const size_t planeSize,
                                   void (*renderOverlays)(void*), void* context, const bool needsTextGrayscale,
                                   const bool foregroundBlack) {
  const int height = renderer.getDisplayHeight();
  const size_t bytes = static_cast<size_t>(renderer.getDisplayWidthBytes()) * height;
  if (!renderer.grayPlanesAreAbsolute() || !lsb || !msb || planeSize < bytes) {
    LOG_ERR("EPS", "Cannot render complete absolute image planes");
    return false;
  }
  for (const auto mode : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
    auto* plane = mode == GfxRenderer::GRAYSCALE_LSB ? lsb : msb;
    // Black/white have the same bit in both absolute planes. Seed the complete
    // page, including non-AA text and transient overlays, before replacing images.
    memcpy(plane, renderer.getFrameBuffer(), bytes);
    renderer.setRenderMode(mode);
    renderer.beginStripTarget(plane, 0, height);
    if (needsTextGrayscale) page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
    if (!page.renderImages(renderer, fontId, marginLeft, marginTop, foregroundBlack)) {
      renderer.endStripTarget();
      return false;
    }
    // Feedback or clipping highlights may overlap the image itself.
    if (renderOverlays) renderOverlays(context);
    renderer.endStripTarget();
  }
  renderer.copyGrayscalePlanes(lsb, msb);
  // BW mode cancels an unfinished absolute pass, so commit the planes first.
  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  renderer.cleanupGrayscaleWithFrameBuffer();
  return true;
}

bool runTiledGrayscalePass(GfxRenderer& renderer, const Page& page, const int fontId, const int marginLeft,
                           const int marginTop, const bool foregroundBlack, const bool needsTextGrayscale,
                           const bool needsImageGrayscale, uint8_t* scratch, const size_t scratchSize,
                           const bool asyncRefreshPending, bool* imageReplayFailed) {
  if (imageReplayFailed) *imageReplayFailed = false;
  bool refreshPending = asyncRefreshPending;
  const auto failedImageReplay = [&]() {
    if (refreshPending) {
      renderer.waitRefreshComplete();
      refreshPending = false;
    }
    renderer.setRenderMode(GfxRenderer::BW);
    if (imageReplayFailed) *imageReplayFailed = true;
    return false;
  };
  if ((!needsTextGrayscale && !needsImageGrayscale) || !renderer.supportsStripGrayscale()) {
    return false;
  }

  const int displayHeight = renderer.getDisplayHeight();
  const int displayWidthBytes = renderer.getDisplayWidthBytes();
  const size_t planeBytes = static_cast<size_t>(displayWidthBytes) * displayHeight;

  // Measure successful async passes with a serial listener. The panel may
  // already be idle by the time we wait, so this measures the observed tail.
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 1 && !defined(SIMULATOR)
  const bool trace = asyncRefreshPending && logSerial;
  const unsigned long started = trace ? micros() : 0;
  unsigned long staged = 0, ready = 0;
#endif
  const auto waitForBase = [&] {
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 1 && !defined(SIMULATOR)
    if (trace) staged = micros();
#endif
    renderer.waitRefreshComplete();
    refreshPending = false;
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 1 && !defined(SIMULATOR)
    if (trace) ready = micros();
#endif
  };
  const auto finish = [&]([[maybe_unused]] const char* path) {
    renderer.setRenderMode(GfxRenderer::BW);
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 1 && !defined(SIMULATOR)
    const unsigned long uploaded = trace ? micros() : 0;
#endif
    renderer.displayGrayBuffer();
    renderer.cleanupGrayscaleWithFrameBuffer();
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 1 && !defined(SIMULATOR)
    if (trace) {
      const unsigned long done = micros();
      const auto heap = MemoryBudget::snapshot();
      LOG_INF("AA", "%s us stage=%lu wait=%lu tail=%lu display+cleanup=%lu free=%u max=%u", path,
              staged - started, ready - staged, uploaded - ready, done - uploaded, heap.freeHeap, heap.maxAllocHeap);
    }
#endif
    return true;
  };

  const auto renderPlaneToBuffer = [&](const GfxRenderer::RenderMode mode, uint8_t* buffer) {
    renderer.setRenderMode(mode);
    // A complete scratch plane needs only one page traversal. The target is
    // separate from the live BW framebuffer, just like an 80-row strip.
    renderer.beginStripTarget(buffer, 0, displayHeight);
    renderer.clearScreen(0x00);
    if (needsTextGrayscale) {
      page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
    }
    const bool ok = !needsImageGrayscale || page.renderImages(renderer, fontId, marginLeft, marginTop);
    renderer.endStripTarget();
    return ok;
  };

  // Async overlap uses up to two transient whole-plane buffers (~48-52 KiB each),
  // freed immediately after upload. Nothing allocates during text grayscale
  // rasterization, so on PSRAM-less C3 (e.g. Xteink X3) a 24 KiB free-heap
  // reserve lets a single 52 KiB LSB plane render in parallel with the ~450 ms
  // panel refresh while keeping ample safety headroom.
  constexpr size_t PLANE_BUFFER_FREE_HEAP_RESERVE = 24 * 1024;
  constexpr size_t PLANE_BUFFER_MAX_ALLOC_RESERVE = 4 * 1024;
  const bool usePsramPlanes = psramHeapAvailable();
  const auto planeBufferFits = [planeBytes, usePsramPlanes] {
    if (usePsramPlanes) {
      constexpr size_t PSRAM_PLANE_RESERVE = 128 * 1024;
      const auto psram = MemoryBudget::psramSnapshot();
      return psram.freeHeap >= planeBytes + PSRAM_PLANE_RESERVE && psram.maxAllocHeap >= planeBytes;
    }
    return ESP.getFreeHeap() >= planeBytes + PLANE_BUFFER_FREE_HEAP_RESERVE &&
           ESP.getMaxAllocHeap() >= planeBytes + PLANE_BUFFER_MAX_ALLOC_RESERVE;
  };
  const auto allocatePlane = [planeBytes, usePsramPlanes] {
    return usePsramPlanes ? makePsramByteBufferNoThrow(planeBytes) : makeHeapByteBufferNoThrow(planeBytes);
  };
  auto lsbPlaneBuf = (asyncRefreshPending && planeBufferFits()) ? allocatePlane() : HeapByteBuffer{};
  auto msbPlaneBuf = (lsbPlaneBuf && planeBufferFits()) ? allocatePlane() : HeapByteBuffer{};

  if (lsbPlaneBuf) {
    if (usePsramPlanes) {
      LOG_INF("EPS", "Using PSRAM grayscale planes: bytes=%u count=%u", static_cast<unsigned>(planeBytes),
              msbPlaneBuf ? 2U : 1U);
    } else {
#if defined(ENABLE_SERIAL_LOG) && defined(LOG_LEVEL) && LOG_LEVEL >= 2
      const auto heap = MemoryBudget::snapshot();
      LOG_DBG("EPS", "Using internal grayscale planes: bytes=%u count=%u free=%u max=%u",
              static_cast<unsigned>(planeBytes), msbPlaneBuf ? 2U : 1U, heap.freeHeap, heap.maxAllocHeap);
#endif
    }
    int preRenderedMsbRows = 0;
    if (msbPlaneBuf && needsTextGrayscale && !needsImageGrayscale && !renderer.grayPlanesAreAbsolute()) {
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      renderer.beginGrayPairTarget(lsbPlaneBuf.get(), msbPlaneBuf.get());
      renderer.clearScreen(0x00);
      page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
      renderer.endStripTarget();
    } else {
      if (!renderPlaneToBuffer(GfxRenderer::GRAYSCALE_LSB, lsbPlaneBuf.get())) return failedImageReplay();
      if (msbPlaneBuf) {
        if (!renderPlaneToBuffer(GfxRenderer::GRAYSCALE_MSB, msbPlaneBuf.get())) return failedImageReplay();
      } else if (asyncRefreshPending && !needsImageGrayscale && needsTextGrayscale && scratch &&
                 scratchSize >= static_cast<size_t>(displayWidthBytes)) {
        preRenderedMsbRows =
            static_cast<int>(std::min(scratchSize / displayWidthBytes, static_cast<size_t>(displayHeight)));
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        renderer.beginStripTarget(scratch, 0, preRenderedMsbRows);
        renderer.clearScreen(0x00);
        page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
        renderer.endStripTarget();
      }
    }

    waitForBase();
    renderer.writeGrayscalePlaneStrip(true, lsbPlaneBuf.get(), 0, displayHeight);
    if (msbPlaneBuf) {
      renderer.writeGrayscalePlaneStrip(false, msbPlaneBuf.get(), 0, displayHeight);
    } else if (preRenderedMsbRows > 0) {
      const size_t prefixBytes = static_cast<size_t>(preRenderedMsbRows) * displayWidthBytes;
      memcpy(lsbPlaneBuf.get(), scratch, prefixBytes);
      if (preRenderedMsbRows < displayHeight) {
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        renderer.beginStripTarget(lsbPlaneBuf.get() + prefixBytes, preRenderedMsbRows,
                                  displayHeight - preRenderedMsbRows);
        renderer.clearScreen(0x00);
        page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
        renderer.endStripTarget();
      }
      renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf.get(), 0, displayHeight);
    } else {
      if (!renderPlaneToBuffer(GfxRenderer::GRAYSCALE_MSB, lsbPlaneBuf.get())) return failedImageReplay();
      renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf.get(), 0, displayHeight);
    }

    return finish(msbPlaneBuf ? "two" : (preRenderedMsbRows ? "one+strip" : "one"));
  }

  const size_t requiredScratchSize =
      static_cast<size_t>(displayWidthBytes) * std::min(displayHeight, GRAYSCALE_STRIP_ROWS);
  if (!scratch || scratchSize < requiredScratchSize) {
    if (asyncRefreshPending) {
      renderer.waitRefreshComplete();
      refreshPending = false;
      // The shadow-free async update does not rebuild the controller's
      // differential baseline. Re-sync it even when grayscale is skipped.
      renderer.cleanupGrayscaleWithFrameBuffer();
    }
    return false;
  }

  // Use all available scratch rows: a retained PSRAM plane visits the page
  // once per mask instead of once per 80-row band. The live BW framebuffer
  // and the display/cleanup sequence remain unchanged.
  const int scratchRows =
      static_cast<int>(std::min(scratchSize / displayWidthBytes, static_cast<size_t>(displayHeight)));
  // On PSRAM-less C3 strip fallback, try a tiny companion strip (~8 KiB) so
  // both LSB and MSB rasterize in a single page traversal instead of two.
  constexpr size_t PAIRED_STRIP_HEAP_RESERVE = 16 * 1024;
  HeapByteBuffer msbStripBuf;
  int pairedStripRows = 0;
  if (needsTextGrayscale && !needsImageGrayscale && !renderer.grayPlanesAreAbsolute()) {
    const size_t msbStripBytes = static_cast<size_t>(displayWidthBytes) * std::min(scratchRows, displayHeight);
    if (usePsramPlanes) {
      msbStripBuf = makePsramByteBufferNoThrow(msbStripBytes);
    } else if (ESP.getFreeHeap() >= msbStripBytes + PAIRED_STRIP_HEAP_RESERVE &&
               ESP.getMaxAllocHeap() >= msbStripBytes + 4 * 1024) {
      msbStripBuf = makeHeapByteBufferNoThrow(msbStripBytes);
    }
    if (msbStripBuf) {
      pairedStripRows = std::min(scratchRows, displayHeight);
    }
  }
  const int activeStripRows = pairedStripRows > 0 ? pairedStripRows : scratchRows;
  // Capture complete line bounds on the first strip; later strips skip all
  // word shaping, font lookups and decorations for lines they cannot touch.
  const GfxRenderer::TextCullingScope textCulling(renderer, activeStripRows < displayHeight);
  bool firstStripPreRendered = false;
  if (asyncRefreshPending) {
    if (!needsImageGrayscale && needsTextGrayscale) {
      const int firstRows = std::min(activeStripRows, displayHeight);
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      if (msbStripBuf) {
        renderer.beginGrayPairStripTarget(scratch, msbStripBuf.get(), 0, firstRows);
      } else {
        renderer.beginStripTarget(scratch, 0, firstRows);
      }
      renderer.clearScreen(0x00);
      page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
      renderer.endStripTarget();
      firstStripPreRendered = true;
    }
    waitForBase();
#if defined(ENABLE_SERIAL_LOG) && defined(LOG_LEVEL) && LOG_LEVEL >= 2
    const auto internal = MemoryBudget::snapshot();
    const auto psram = MemoryBudget::psramSnapshot();
    LOG_DBG("EPS", "Grayscale plane staging unavailable; using %s strip scratch (plane=%u internal=%u/%u psram=%u/%u)",
            msbStripBuf ? "paired" : "single", static_cast<unsigned>(planeBytes), internal.freeHeap,
            internal.maxAllocHeap, psram.freeHeap, psram.maxAllocHeap);
#endif
  }

  if (msbStripBuf) {
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
    int y = 0;
    if (firstStripPreRendered) {
      const int firstRows = std::min(activeStripRows, displayHeight);
      renderer.writeGrayscalePlaneStrip(true, scratch, 0, firstRows);
      renderer.writeGrayscalePlaneStrip(false, msbStripBuf.get(), 0, firstRows);
      y = firstRows;
    }
    for (; y < displayHeight; y += activeStripRows) {
      const int rows = std::min(activeStripRows, displayHeight - y);
      renderer.beginGrayPairStripTarget(scratch, msbStripBuf.get(), y, rows);
      renderer.clearScreen(0x00);
      page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
      renderer.endStripTarget();
      renderer.writeGrayscalePlaneStrip(true, scratch, y, rows);
      renderer.writeGrayscalePlaneStrip(false, msbStripBuf.get(), y, rows);
    }
    return finish("paired-strips");
  }

  const auto renderPlane = [&](const GfxRenderer::RenderMode mode, const bool lsbPlane) {
    renderer.setRenderMode(mode);
    int y = 0;
    if (lsbPlane && firstStripPreRendered) {
      const int firstRows = std::min(scratchRows, displayHeight);
      renderer.writeGrayscalePlaneStrip(true, scratch, 0, firstRows);
      y = firstRows;
    }
    for (; y < displayHeight; y += scratchRows) {
      const int rows = std::min(scratchRows, displayHeight - y);
      renderer.beginStripTarget(scratch, y, rows);
      renderer.clearScreen(0x00);
      if (needsTextGrayscale) {
        page.renderText(renderer, fontId, marginLeft, marginTop, foregroundBlack);
      }
      const bool ok = !needsImageGrayscale || page.renderImages(renderer, fontId, marginLeft, marginTop);
      renderer.endStripTarget();
      if (!ok) return false;
      renderer.writeGrayscalePlaneStrip(lsbPlane, scratch, y, rows);
    }
    return true;
  };

  if (!renderPlane(GfxRenderer::GRAYSCALE_LSB, true) || !renderPlane(GfxRenderer::GRAYSCALE_MSB, false))
    return failedImageReplay();

  return finish("single-strips");
}

}  // namespace EpubGrayscale
