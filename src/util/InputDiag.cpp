#include "InputDiag.h"

#ifdef INPUT_DIAG

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SdCardFont.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <pthread.h>
#include <sys/lock.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>

#include "activities/RenderLock.h"
// Generated per build by scripts/ost_version.py. Included only here and in HalSystem, so a new
// build number recompiles those two files rather than the whole tree.
#include <ostBuildId.generated.h>

namespace {
constexpr char DIAG_PATH[] = "/input-diag.txt";
constexpr unsigned long FLUSH_INTERVAL_MS = 5000;
// Split the poll intervals by CPU tier. LOW_POWER_FREQ is 10 MHz on X3 and 80 MHz on PSRAM boards,
// against a normal 160 MHz, so any threshold between the two tiers works.
constexpr uint32_t FULL_SPEED_MIN_MHZ = 120;

// Plain statics, not atomics: written only from the main loop, and read back by flush() on the same
// task. Nothing here is load-bearing, so a torn value would only misreport a diagnostic.
unsigned long lastSampleAt = 0;
unsigned long lastFlushAt = 0;
uint32_t pollGapMaxFullMs = 0;
uint32_t pollGapMaxLowMs = 0;
uint32_t samplesLowPower = 0;
uint32_t debounceEpisodes = 0;
uint32_t committedEdges = 0;
uint32_t cpuMhzMin = 0;
bool wasPending = false;
// Written from the render task, read by flush() on the main task. Aligned 32-bit scalars on a
// single core, and nothing downstream acts on them, so a stale read only misreports a diagnostic.
// Glyphs a render read one at a time, because the prewarm did not cover them. A prewarm that names
// the wrong font reports success and drops no data, so this is the only number that shows it: it
// climbs by a screenful on every repaint while ui_prewarm_fail stays at zero.
uint32_t onDemandGlyphsLast = 0;
uint32_t onDemandGlyphsMax = 0;
char onDemandGlyphsMaxName[16] = "-";

// UI glyph prewarms that reported failure: the text stayed on the on-demand path, so the screen
// draws through SdCardFont's 8-entry overflow ring. Counted because the failure is silent from the
// outside -- the screen just gets slow -- and the usual cause is that the mini bitmap arena no
// longer fits in one contiguous block, which heap_max_alloc alone cannot confirm.
uint32_t uiPrewarmFailCount = 0;
uint32_t uiPrewarmFailMinAlloc = 0;

// Heap the frame's glyph prewarm consumed, worst case, and the samples the two brackets take.
int32_t uiPrewarmHeapMax = 0;
uint32_t uiPrewarmHeapAtBegin = 0;
uint32_t renderHeapAtStart = 0;

// Geometry of the last list screen built (see noteListBand).
int16_t listBandY = 0;
int16_t listBandHeight = 0;
int16_t listRowHeightPx = 0;
int16_t listVisibleRowCount = 0;
int16_t listScreenHeight = 0;

uint32_t renderMaxMs = 0;
uint32_t renderMaxAtMs = 0;  // uptime when render_max was set, to line it up with the other logs
uint32_t renderLastMs = 0;
uint32_t renderCount = 0;
// Which activity produced renderMaxMs. render_log's 12-entry ring rolls the culprit
// out of view long before a slow session ends; this pins it for the whole session.
constexpr uint8_t RENDER_MAX_NAME_LEN = 16;
char renderMaxName[RENDER_MAX_NAME_LEN] = {};

// Mini-arena rebuilds, last render and worst render. The on-demand counter stays at zero when a
// caller warms one string at a time, because a rebuild reads into the arena rather than the
// overflow ring; these are what show it.
uint32_t miniRebuildsLast = 0;
uint32_t miniRebuildsMax = 0;
uint32_t miniRebuildMsTotal = 0;
char miniRebuildsMaxName[RENDER_MAX_NAME_LEN] = {};

// Ring of the most recent renders, so the report shows the shape over time rather than one maximum
// with no context. Names are truncated rather than pointed at: the activity that produced a render
// is deleted on navigation, so keeping the pointer would dangle by the time flush() reads it.
constexpr uint8_t RENDER_LOG_SIZE = 12;
constexpr uint8_t RENDER_NAME_LEN = 12;
struct RenderEntry {
  char name[RENDER_NAME_LEN];
  uint32_t ms;
  // Mini-arena rebuilds during this render. Sits beside the duration because that is the only
  // pairing that separates a render that is slow from a render that rebuilt the glyph arena once
  // per string it drew -- the two look identical in every other figure here.
  uint16_t miniRebuilds;
  // Free heap and the largest run available at the end of this render, in KB. Two numbers because
  // they answer different questions: free falling and never recovering is something not being given
  // back, while free holding steady as the largest run shrinks is fragmentation. The prewarm
  // failures that made a file browser page take six seconds happened with 2 KB as the largest run,
  // which neither a snapshot at flush time nor a session minimum could have shown.
  uint16_t heapFreeKb;
  uint16_t heapMaxAllocKb;
  // Heap this render consumed, in KB: positive means it took memory and had not given it back by
  // the time it finished. A page turn in a file list read -46 here while its cost went from 473 ms
  // to 19 s, which is the difference between a render that is slow and a render that is expensive.
  int16_t heapDeltaKb;
};
RenderEntry renderLog[RENDER_LOG_SIZE] = {};
uint8_t renderLogNext = 0;

// File-scope so flush() stays inside the 256-byte stack budget for locals. Only the main loop task
// calls flush(), so there is no second writer.
// Sized with headroom: the report already filled 1279 of a 1280-byte buffer, which truncated the
// trailing legend and would have silently dropped whatever line was added next.
char reportBuf[2304];

// The report is written in parts that reuse reportBuf, so its size bounds one
// part, not the whole file (the whole file outgrew it once font_copy= arrived,
// and a full buffer used to skip the write entirely).
void writeReportPart(HalFile& file, int len) {
  if (len <= 0) return;
  if (static_cast<size_t>(len) >= sizeof(reportBuf)) len = static_cast<int>(sizeof(reportBuf) - 1);
  file.write(reinterpret_cast<const uint8_t*>(reportBuf), static_cast<size_t>(len));
}

constexpr char kReportNotes[] =
    "\n"
    "# render_log entries are name:ms@freeKB/maxAllocKB+consumedKB rRebuilds, oldest first.\n"
    "# poll_gap_* is the interval between button samples. A press shorter than\n"
    "# the gap in force at the time cannot be committed at all.\n"
    "# One clean press = 2 episodes (down, up) and 2 edges. episodes well above\n"
    "# edges means presses reached the pin and were dropped by the debounce.\n"
    "# render_* covers drawing plus the panel refresh. The refresh alone is a\n"
    "# few hundred ms, so a much larger figure is drawing time, not the panel.\n"
    "# render_log is name:ms per render, oldest first.\n"
    "# vert_* splits the vertical draw of the last page. cells and groups are counts,\n"
    "# so ms/cell and ms/group say whether the cost is per call or in one place.\n"
    "# page_* splits one page render: glyph prewarm from the card, drawing, then the\n"
    "# panel refresh. Whichever dominates is where a page turn's cost actually is.\n"
    "# heap_max_alloc is the largest single block still obtainable. A ZIP inflate\n"
    "# buffer needs one contiguous block, so that number matters more than the total.\n"
    "# build_chunk_max_ms is the single slowest Section::buildSomeMore() call this\n"
    "# session -- it has no internal time budget, so one pathological page freezes\n"
    "# input for its whole duration. pages=X..Y is the watermark before/after the\n"
    "# call; the slow content is in that page range of the given spine index.\n"
    "# build_total_max_ms is the worst render's summed buildSomeMore() time across\n"
    "# all its chunks. A high total with a low build_chunk_max_ms means many small\n"
    "# chunks, not one slow page -- chunks=N says how many it took to catch up.\n"
    "# heap_min_log lists each fall of the heap low-water mark (512 B or more), newest\n"
    "# first. The fall happened after the `after` point and before the `in` hook saw it.\n"
    "# A page render passes, in order: open:built (start) pg:load pg:prewarm pg:bw pg:disp,\n"
    "# then pg:planes, or pg:scratch pg:lsb pg:msb, and ends at open:page1.\n";

// Last and worst page-render phase split.
// What the last page scope's scan handed to the prewarm, and how often prewarm()
// bailed at its entry (scratch alloc / zero budget). Together with the rebuild
// counters these pin WHERE the per-page warm dies: zero scan bytes = the hook
// never fired; bytes>0 with entry-fails climbing = prewarm can't even start;
// bytes>0, no fails, no rebuilds = subset-hit against data the draw can't see.
uint32_t scanLastBytes = 0;
uint8_t scanLastFonts = 0;
uint32_t scanZeroCount = 0;
uint32_t prewarmEntryFailsTotal = 0;
// Draws whose font found no free scan slot: their glyphs were never prewarmed.
uint32_t scanFontOverflowTotal = 0;

// Book-open heap checkpoints (see noteOpenStage in the header). KB resolution is
// enough to attribute an ~85KB footprint; labels are truncated to keep the line short.
constexpr uint8_t OPEN_STAGE_COUNT = 6;
struct OpenStage {
  char label[8] = "";
  uint16_t freeKb = 0;
  uint16_t maxAllocKb = 0;
};
OpenStage openStages[OPEN_STAGE_COUNT];

// Reader-teardown heap figures (see noteCloseHeap in the header). 0 = no close yet.
uint16_t closeBeforeFreeKb = 0;
uint16_t closeAfterFreeKb = 0;
uint16_t closeAfterMaxKb = 0;

uint32_t pageRenderPrewarmMs = 0;
uint32_t pageRenderDrawMs = 0;
uint32_t pageRenderDisplayMs = 0;
uint32_t pageRenderPrewarmMaxMs = 0;
uint32_t pageRenderDrawMaxMs = 0;
uint32_t pageRenderDisplayMaxMs = 0;

uint32_t pageBlocksMs = 0;
uint32_t pageStatusBarMs = 0;

// renderVertical's split for the last page drawn.
uint32_t vertBodyMs = 0;
uint32_t vertBodyCells = 0;
uint32_t vertRubyMeasureMs = 0;
uint32_t vertRubyDrawMs = 0;
uint32_t vertRubyGroups = 0;

// The worst grayscale pair seen, kept by LSB duration. Both planes run the same
// loops, so a lopsided pair means the first pass warmed something -- these say
// what: glyphs fetched one at a time, or .pxc draws that went back to the card.
uint32_t aaWorstLsbMs = 0;
uint32_t aaWorstAtMs = 0;
uint32_t aaWorstLsbGlyphs = 0;
uint32_t aaWorstLsbSdMs = 0;
uint32_t aaWorstLsbSdDraws = 0;
uint32_t aaWorstMsbMs = 0;
uint32_t aaWorstMsbGlyphs = 0;
uint32_t aaWorstMsbSdMs = 0;
uint32_t aaWorstMsbSdDraws = 0;

// Snapshot of the RTC log ring taken at a failure, waiting to be written out.
constexpr char LOG_PATH[] = "/input-diag-log.txt";
char capturedLogs[2048 + 32];  // the build line on top of the log
bool capturedLogsPending = false;
bool capturedLogsIsFailure = false;

// Worst single buildSomeMore() call this session, by duration.
uint32_t buildChunkMaxMs = 0;
int buildChunkMaxSpineIndex = -1;
uint16_t buildChunkMaxPageBefore = 0;
uint16_t buildChunkMaxPageAfter = 0;

// Worst render-level total across all buildSomeMore() calls made to catch one page up,
// by summed duration -- distinct from buildChunkMaxMs, which only sees the single worst
// chunk and misses a render slowed by many small ones.
uint32_t buildTotalMaxMs = 0;
int buildTotalMaxSpineIndex = -1;
int buildTotalMaxChunkCount = 0;

// Smallest headroom any layout pass started with this session, and the token count that
// needed it. UINT32_MAX until the first pass so an untouched session prints nothing useful
// rather than a misleading zero.
uint32_t buildHeadroomMinFree = UINT32_MAX;
uint32_t buildHeadroomMinMaxAlloc = 0;
uint32_t buildHeadroomMinWords = 0;
uint32_t buildHeadroomMaxWords = 0;

// Ring of the last per-glyph fetches, newest last.
constexpr uint8_t GLYPH_MISS_EVENTS = 24;
struct GlyphMissEvent {
  uint32_t codepoint;
  uint8_t style;
};
GlyphMissEvent glyphMissEvents[GLYPH_MISS_EVENTS] = {};
uint32_t glyphMissTotal = 0;

// The .cpfont in use and what it costs before any page: see noteFontChoice.
char fontName[32] = "";
uint8_t fontStyles = 0;
uint8_t fontAdvanceY = 0;
uint32_t fontGlyphs = 0;
uint32_t fontResidentBytes = 0;
bool fontFromFlash = false;
uint32_t fontFlashBytes = 0;
uint8_t fontScaleNum = 1;
uint8_t fontScaleDen = 1;

// Grayscale plane loops split into compose-in-RAM and push-to-panel.
bool aaWorstArmed = false;
uint32_t sdClockHz = 0;

constexpr uint8_t FONT_COPY_EVENTS = 3;
char fontCopyEvents[FONT_COPY_EVENTS][160] = {};

// When the heap watermark (ESP.getMinFreeHeap) falls, and what had just run.
// The watermark is global and says nothing about when; checking it at every
// hook below brackets the drop between two named points: `in` is the hook that
// saw it (the work that just finished), `after` the named point before that.
// A drop seen from the idle loop keeps the last named point as its bracket.
constexpr uint8_t HEAP_MIN_EVENTS = 6;
constexpr uint32_t HEAP_MIN_STEP = 512;  // smaller moves are noise, not an event
struct HeapMinEvent {
  uint32_t ms;
  uint32_t minFree;
  uint32_t freeNow;
  uint32_t maxNow;
  char in[20];
  char after[20];
};
HeapMinEvent heapMinEvents[HEAP_MIN_EVENTS] = {};
uint32_t heapMinEventTotal = 0;
uint32_t heapMinRecorded = UINT32_MAX;
char heapLastPoint[20] = "boot";
// heap-low.txt is rewritten each time a new low is recorded with this little left.
constexpr uint32_t HEAP_LOW_SNAPSHOT_BELOW = 16 * 1024;

void formatPoint(char* out, size_t outLen, const char* tag, const char* detail) {
  if (detail == nullptr || detail[0] == '\0') {
    snprintf(out, outLen, "%s", tag);
    return;
  }
  // First word of the detail only: image lines carry sizes after it.
  size_t n = 0;
  while (detail[n] != '\0' && detail[n] != ' ' && n < 12) n++;
  snprintf(out, outLen, "%s:%.*s", tag, static_cast<int>(n), detail);
}

void snapshotHeapLow(const char* in, const char* after, uint32_t minFree, uint32_t freeNow);
void snapshotBuildLowIfLower(const char* point);
void writeHeapLowIfPending();

void checkHeapMin(const char* tag, const char* detail = nullptr) {
  const uint32_t minFree = ESP.getMinFreeHeap();
  const bool named = strcmp(tag, "loop") != 0;
  if (heapMinRecorded == UINT32_MAX || minFree + HEAP_MIN_STEP <= heapMinRecorded) {
    HeapMinEvent& e = heapMinEvents[heapMinEventTotal % HEAP_MIN_EVENTS];
    e.ms = millis();
    e.minFree = minFree;
    e.freeNow = ESP.getFreeHeap();
    e.maxNow = ESP.getMaxAllocHeap();
    formatPoint(e.in, sizeof(e.in), tag, detail);
    snprintf(e.after, sizeof(e.after), "%s", heapLastPoint);
    heapMinEventTotal++;
    heapMinRecorded = minFree;
    // Low enough to matter: record who holds the heap at this moment. Any task may take the
    // snapshot (the heap walk touches no storage); flush() writes it once storage is free.
    if (e.freeNow < HEAP_LOW_SNAPSHOT_BELOW) snapshotHeapLow(e.in, e.after, minFree, e.freeNow);
  }
  if (named) formatPoint(heapLastPoint, sizeof(heapLastPoint), tag, detail);
}
uint32_t fontCopyTotal = 0;
// Vertical page geometry, sampled once per chapter build (see noteVerticalLayout).
uint16_t vertCell = 0, vertPitch = 0, vertRubyReserve = 0, vertViewportW = 0, vertViewportH = 0;
// Sized reader-font variants (see noteFontVariant).
uint32_t variantLoads = 0, variantSkips = 0, variantMinMaxAlloc = UINT32_MAX;
uint8_t variantLastLoaded = 0, variantLastSkipped = 0;
// Layout give-ups: the count, and which check refused last (see noteLayoutGiveUp).
uint32_t layoutGiveUps = 0;
uint8_t layoutGiveUpKind = 0;
uint32_t layoutGiveUpTokens = 0;
uint32_t layoutGiveUpFree = 0;
uint32_t layoutGiveUpMaxAlloc = 0;

uint32_t aaRefreshWaitMs = 0;
uint32_t aaRefreshWaitMaxMs = 0;
uint32_t aaLsbDrawMs = 0;
uint32_t aaLsbPushMs = 0;
uint32_t aaMsbDrawMs = 0;
uint32_t aaMsbPushMs = 0;

// Section-build phases: pages written to the card, and the advance-table work the measuring did.
uint32_t buildPageWrites = 0;
uint32_t buildPageWriteMs = 0;
uint32_t buildFontCalls = 0;
uint32_t buildFontMs = 0;
uint32_t buildFontTableMax = 0;
uint32_t buildFontTableLimit = 0;
uint32_t buildFontFullSkips = 0;
uint32_t buildAdvOnlyCalls = 0;
uint32_t buildAdvOnlySdReads = 0;
uint32_t buildAdvOnlyMs = 0;

// Page-glyph prewarm budgets. The minimum is what the tightest page got; clips count the pages
// that wanted more glyphs than the heap would pay for.
uint32_t prewarmBudgetMin = UINT32_MAX;
uint32_t prewarmBudgetMinWanted = 0;
uint32_t prewarmBudgetMinFree = 0;
uint32_t prewarmBudgetClips = 0;

// Next-chapter lookahead build (EpubReaderActivity::tickLookaheadBuild): kept apart from the
// foreground build counters so a slow idle tick and a slow chapter crossing stay tellable.
uint32_t lookaheadStarts = 0;
uint32_t lookaheadCompletions = 0;
uint32_t lookaheadTicks = 0;
uint32_t lookaheadReleases = 0;
uint32_t aaAborts = 0;
uint32_t lookaheadPages = 0;
uint32_t lookaheadTotalMs = 0;
uint32_t lookaheadChunkMaxMs = 0;
int lookaheadChunkMaxSpineIndex = -1;
uint32_t lookaheadChunkMaxMhz = 0;
}  // namespace

void InputDiag::sample(const unsigned long nowMs, const bool committedEdge, const bool debouncePending) {
  checkHeapMin("loop");
  const uint32_t mhz = getCpuFrequencyMhz();
  if (cpuMhzMin == 0 || mhz < cpuMhzMin) {
    cpuMhzMin = mhz;
  }

  if (lastSampleAt != 0) {
    const uint32_t gap = static_cast<uint32_t>(nowMs - lastSampleAt);
    if (mhz < FULL_SPEED_MIN_MHZ) {
      samplesLowPower++;
      if (gap > pollGapMaxLowMs) pollGapMaxLowMs = gap;
    } else if (gap > pollGapMaxFullMs) {
      pollGapMaxFullMs = gap;
    }
  }
  lastSampleAt = nowMs;

  // Count episodes rather than samples: one raw change stays pending across several fast re-polls
  // while it waits out the debounce window, and that is one press, not several.
  if (debouncePending && !wasPending) {
    debounceEpisodes++;
  }
  wasPending = debouncePending;

  if (committedEdge) {
    committedEdges++;
  }
}

void InputDiag::noteListBand(const int bandY, const int bandHeight, const int rowHeight, const int visibleRows,
                             const int screenHeight) {
  listBandY = static_cast<int16_t>(bandY);
  listBandHeight = static_cast<int16_t>(bandHeight);
  listRowHeightPx = static_cast<int16_t>(rowHeight);
  listVisibleRowCount = static_cast<int16_t>(visibleRows);
  listScreenHeight = static_cast<int16_t>(screenHeight);
}

void InputDiag::noteRenderStart() { renderHeapAtStart = ESP.getFreeHeap(); }

void InputDiag::noteUiPrewarmBegin() { uiPrewarmHeapAtBegin = ESP.getFreeHeap(); }

void InputDiag::noteUiPrewarmEnd() {
  if (uiPrewarmHeapAtBegin == 0) return;
  const int32_t consumed = static_cast<int32_t>(uiPrewarmHeapAtBegin) - static_cast<int32_t>(ESP.getFreeHeap());
  if (consumed > uiPrewarmHeapMax) uiPrewarmHeapMax = consumed;
  uiPrewarmHeapAtBegin = 0;
}

void InputDiag::noteRender(const char* activityName, const unsigned long durationMs, const uint32_t onDemandGlyphs,
                           const uint32_t miniRebuilds, const uint32_t miniRebuildMs) {
  checkHeapMin("render", activityName);
  renderLastMs = static_cast<uint32_t>(durationMs);
  if (renderLastMs > renderMaxMs) {
    renderMaxMs = renderLastMs;
    renderMaxAtMs = static_cast<uint32_t>(millis());
    snprintf(renderMaxName, sizeof(renderMaxName), "%s", activityName ? activityName : "?");
  }
  renderCount++;

  onDemandGlyphsLast = onDemandGlyphs;
  if (onDemandGlyphs > onDemandGlyphsMax) {
    onDemandGlyphsMax = onDemandGlyphs;
    snprintf(onDemandGlyphsMaxName, sizeof(onDemandGlyphsMaxName), "%s", activityName ? activityName : "?");
  }

  miniRebuildsLast = miniRebuilds;
  miniRebuildMsTotal += miniRebuildMs;
  if (miniRebuilds > miniRebuildsMax) {
    miniRebuildsMax = miniRebuilds;
    snprintf(miniRebuildsMaxName, sizeof(miniRebuildsMaxName), "%s", activityName ? activityName : "?");
  }

  RenderEntry& entry = renderLog[renderLogNext];
  snprintf(entry.name, sizeof(entry.name), "%s", activityName ? activityName : "?");
  entry.ms = renderLastMs;
  entry.miniRebuilds = static_cast<uint16_t>(miniRebuilds > 0xFFFF ? 0xFFFF : miniRebuilds);
  const uint32_t heapNow = ESP.getFreeHeap();
  entry.heapFreeKb = static_cast<uint16_t>(heapNow / 1024);
  entry.heapMaxAllocKb = static_cast<uint16_t>(ESP.getMaxAllocHeap() / 1024);
  const int32_t consumed = static_cast<int32_t>(renderHeapAtStart) - static_cast<int32_t>(heapNow);
  entry.heapDeltaKb = renderHeapAtStart == 0 ? 0 : static_cast<int16_t>(consumed / 1024);
  renderHeapAtStart = 0;
  renderLogNext = static_cast<uint8_t>((renderLogNext + 1) % RENDER_LOG_SIZE);
}

void InputDiag::noteOpenBegin() {
  for (auto& s : openStages) {
    s.label[0] = '\0';
    s.freeKb = 0;
    s.maxAllocKb = 0;
  }
  Storage.remove("/open-heap.txt");
}

void InputDiag::noteCloseHeap(const uint32_t beforeFreeKb, const uint32_t afterFreeKb, const uint32_t afterMaxKb) {
  checkHeapMin("close");
  closeBeforeFreeKb = static_cast<uint16_t>(beforeFreeKb);
  closeAfterFreeKb = static_cast<uint16_t>(afterFreeKb);
  closeAfterMaxKb = static_cast<uint16_t>(afterMaxKb);
}

void InputDiag::noteOpenStage(const uint8_t slot, const char* label) {
  checkHeapMin("open", label);
  if (slot >= OPEN_STAGE_COUNT) return;
  auto& s = openStages[slot];
  if (s.label[0] != '\0') return;  // write-once until the next noteOpenBegin()
  snprintf(s.label, sizeof(s.label), "%s", label ? label : "?");
  s.freeKb = static_cast<uint16_t>(ESP.getFreeHeap() / 1024);
  s.maxAllocKb = static_cast<uint16_t>(ESP.getMaxAllocHeap() / 1024);

  // Also rewrite a dedicated file immediately: the periodic flush() skips while a RenderLock is
  // held, which is the whole of a blocking section build -- exactly where the open sequence dies.
  // A crash then loses every stage. Rewriting all recorded stages per checkpoint survives it
  // (HalStorage has no append mode; the file is a few lines, so the rewrite is negligible).
  HalFile f;
  if (Storage.openFileForWrite("DIAG", "/open-heap.txt", f)) {
    char line[48];
    for (const auto& stage : openStages) {
      if (stage.label[0] == '\0') continue;
      const int n =
          snprintf(line, sizeof(line), "%s: free=%uKB maxAlloc=%uKB\n", stage.label, stage.freeKb, stage.maxAllocKb);
      if (n > 0) f.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(n));
    }
  }
}

namespace {
// 48 rather than 24: one image writes up to five lines (img, probe, extract,
// decode, placed, plus the fit bounds), so a ten-picture chapter overran the
// ring and dropped exactly the entries an investigation wanted -- the first
// images of the chapter. 48 x 96B is 4.6KB of static DRAM, and only in a
// diagnostic build.
constexpr uint8_t IMG_EVENT_COUNT = 48;
char imgEvents[IMG_EVENT_COUNT][96];
uint32_t imgEventCount = 0;  // total recorded; ring position = count % IMG_EVENT_COUNT
}  // namespace

// Allocation tags (diag env links with -Wl,--wrap=malloc/calloc/realloc). Each block is 12 bytes
// longer than asked and ends with: the malloc caller, then the first two further code addresses
// found on the caller's stack. operator new and std::string go through malloc, so the first tag
// names libstdc++ and the stack ones name the code that wanted the memory. dumpHeapMap reads them
// back from the end of every used block (the poisoning header holds the requested size). Nothing
// changes for free(): the tag rides inside the block.
namespace {
constexpr size_t ALLOC_TAG_BYTES = 12;
// Without the malloc wrappers the last 12 bytes of a block are the caller's data, not a tag.
#ifdef INPUT_DIAG_ALLOC_TAGS
constexpr bool ALLOC_TAGS = true;
#else
constexpr bool ALLOC_TAGS = false;
#endif
inline bool looksLikeCode(const uint32_t v) {
  return (v >= 0x42000000u && v < 0x42800000u) || (v >= 0x40380000u && v < 0x403E0000u);
}
// Addresses that name no owner: the malloc wrappers themselves and libstdc++'s operator new
// family (new, new[], and their nothrow forms sit next to each other). Tags made only of these
// said "operator new[] (nothrow)" for 65 KB of the heap and nothing more (heap-low, 2026-09-26).
#ifdef INPUT_DIAG_ALLOC_TAGS
bool isAllocPlumbing(uint32_t v);

inline void writeAllocTag(void* p, const size_t n, void* ra) {
  if (p == nullptr) return;
  uint32_t tag[3] = {0, 0, 0};
  uint8_t found = 0;
  const uint32_t first = reinterpret_cast<uint32_t>(ra);
  if (!isAllocPlumbing(first)) tag[found++] = first;
  // Walk the stack above this frame for the next return addresses (no frame pointers on this
  // build, so this is a heuristic: code addresses spilled by the callers).
  volatile uint32_t probe = 0;
  const uint32_t* sp = reinterpret_cast<const uint32_t*>(const_cast<uint32_t*>(&probe));
  for (uint32_t i = 0; i < 96 && found < 3; i++) {
    const uint32_t v = sp[i];
    if (!looksLikeCode(v) || isAllocPlumbing(v)) continue;
    if (v == tag[0] || v == tag[1]) continue;
    tag[found++] = v;
  }
  memcpy(static_cast<uint8_t*>(p) + n, tag, sizeof(tag));
}
#endif
}  // namespace

// Allocation owner tags are opt-in: every malloc/calloc/realloc walks up to 96 stack words and
// grows the block by 12 bytes, which made a 187-page chapter build take 35.9 s against ~10 s
// without diagnostics (2026-09-28). Define INPUT_DIAG_ALLOC_TAGS together with
// -Wl,--wrap=malloc/calloc/realloc when the heap maps need their by= owners.
#ifdef INPUT_DIAG_ALLOC_TAGS
extern "C" {
void* __wrap_malloc(size_t n);
void* __wrap_calloc(size_t count, size_t n);
void* __wrap_realloc(void* p, size_t n);
}

namespace {
bool isAllocPlumbing(const uint32_t v) {
  static uint32_t newLo = 0, newHi = 0;
  if (newLo == 0) {
    const uint32_t a[] = {
        reinterpret_cast<uint32_t>(static_cast<void* (*)(size_t)>(&::operator new)),
        reinterpret_cast<uint32_t>(static_cast<void* (*)(size_t)>(&::operator new[])),
        reinterpret_cast<uint32_t>(static_cast<void* (*)(size_t, const std::nothrow_t&) noexcept>(&::operator new)),
        reinterpret_cast<uint32_t>(static_cast<void* (*)(size_t, const std::nothrow_t&) noexcept>(&::operator new[])),
    };
    newLo = *std::min_element(a, a + 4);
    newHi = *std::max_element(a, a + 4);
  }
  if (v >= newLo && v < newHi + 0x80) return true;
  const uint32_t w[] = {reinterpret_cast<uint32_t>(&__wrap_malloc), reinterpret_cast<uint32_t>(&__wrap_calloc),
                        reinterpret_cast<uint32_t>(&__wrap_realloc)};
  for (const uint32_t f : w) {
    if (v >= f && v < f + 0x80) return true;
  }
  return false;
}
}  // namespace

extern "C" {
void* __real_malloc(size_t n);
void* __real_calloc(size_t count, size_t n);
void* __real_realloc(void* p, size_t n);
void* __wrap_malloc(size_t n) {
  void* p = __real_malloc(n + ALLOC_TAG_BYTES);
  writeAllocTag(p, n, __builtin_return_address(0));
  return p;
}
void* __wrap_calloc(size_t count, size_t n) {
  const size_t total = count * n;
  if (n != 0 && total / n != count) return nullptr;
  void* p = __real_calloc(1, total + ALLOC_TAG_BYTES);
  writeAllocTag(p, total, __builtin_return_address(0));
  return p;
}
void* __wrap_realloc(void* old, size_t n) {
  if (n == 0) return __real_realloc(old, 0);
  void* p = __real_realloc(old, n + ALLOC_TAG_BYTES);
  writeAllocTag(p, n, __builtin_return_address(0));
  return p;
}
}
#endif

namespace {
struct HeapBlockRec {
  uint32_t addr;
  uint32_t size;
  uint8_t used;
  uint8_t head[16];
  uint32_t tag[3];
};
struct HeapWalkCtx {
  HeapBlockRec* recs;
  uint16_t count;
  uint16_t capacity;
  uint32_t smallUsedCount;
  uint32_t smallUsedBytes;
  uint32_t smallFreeCount;
  uint32_t smallFreeBytes;
  uint32_t usedBytes;
  uint32_t freeBytes;
  uint32_t dropped;
};
// Every used block: the fragmentation seen after reading came from ~15 blocks under 256 B left
// inside the one large free region (2026-09-25), so the small ones are the ones to name.
constexpr uint32_t HEAP_MAP_MIN_USED = 0;
constexpr uint32_t HEAP_MAP_MIN_FREE = 256;

// Runs with the heap locked: no allocation, no I/O, only copying into the prepared array.
bool heapWalkRecord(walker_heap_into_t, walker_block_info_t block, void* user) {
  auto* ctx = static_cast<HeapWalkCtx*>(user);
  if (block.used) {
    ctx->usedBytes += block.size;
  } else {
    ctx->freeBytes += block.size;
  }
  const bool keep = block.used ? block.size >= HEAP_MAP_MIN_USED : block.size >= HEAP_MAP_MIN_FREE;
  if (!keep) {
    if (block.used) {
      ctx->smallUsedCount++;
      ctx->smallUsedBytes += block.size;
    } else {
      ctx->smallFreeCount++;
      ctx->smallFreeBytes += block.size;
    }
    return true;
  }
  if (ctx->count >= ctx->capacity) {
    ctx->dropped++;
    return true;
  }
  HeapBlockRec& r = ctx->recs[ctx->count++];
  r.addr = reinterpret_cast<uint32_t>(block.ptr);
  r.size = block.size;
  r.used = block.used ? 1 : 0;
  memset(r.head, 0, sizeof(r.head));
  memset(r.tag, 0, sizeof(r.tag));
  if (block.used) {
    memcpy(r.head, block.ptr, block.size < sizeof(r.head) ? block.size : sizeof(r.head));
    // Poisoning header: 4-byte magic, then the requested size; the tag is its last 12 bytes.
    uint32_t requested = 0;
    if (block.size >= 8) memcpy(&requested, static_cast<const uint8_t*>(block.ptr) + 4, sizeof(requested));
    if (ALLOC_TAGS && requested >= ALLOC_TAG_BYTES && requested + 8 <= block.size) {
      memcpy(r.tag, static_cast<const uint8_t*>(block.ptr) + 8 + requested - ALLOC_TAG_BYTES, sizeof(r.tag));
    }
  }
  return true;
}
}  // namespace

namespace {
// heap-low.txt: who holds the heap when the low-water mark falls below HEAP_LOW_SNAPSHOT_BELOW.
// dumpHeapMap needs a 14 KB array and cannot run there, so this aggregates used blocks by their
// allocation tag into a fixed static table during the walk (no allocation, heap locked) and
// writes the largest owners. The chapter build's heap fell page by page to 6.2 KB free
// (2026092609, in=pagewrite after=pagewrite): something accumulates across pages.
constexpr uint8_t HEAP_LOW_OWNERS = 40;
struct HeapOwner {
  uint32_t tag[3];
  uint32_t bytes;
  uint16_t blocks;
  uint32_t largest;
};
struct HeapLowCtx {
  HeapOwner owners[HEAP_LOW_OWNERS];
  uint8_t used;
  uint32_t overflowBytes;
  uint16_t overflowBlocks;
  uint32_t usedBytes;
  uint32_t freeBytes;
  uint32_t largestFree;
};
HeapLowCtx heapLow;

bool heapLowRecord(walker_heap_into_t, walker_block_info_t block, void* user) {
  auto* ctx = static_cast<HeapLowCtx*>(user);
  if (!block.used) {
    ctx->freeBytes += block.size;
    if (block.size > ctx->largestFree) ctx->largestFree = block.size;
    return true;
  }
  ctx->usedBytes += block.size;
  uint32_t tag[3] = {0, 0, 0};
  uint32_t requested = 0;
  if (block.size >= 8) memcpy(&requested, static_cast<const uint8_t*>(block.ptr) + 4, sizeof(requested));
  if (ALLOC_TAGS && requested >= ALLOC_TAG_BYTES && requested + 8 <= block.size) {
    memcpy(tag, static_cast<const uint8_t*>(block.ptr) + 8 + requested - ALLOC_TAG_BYTES, sizeof(tag));
    if (!looksLikeCode(tag[0])) tag[0] = tag[1] = tag[2] = 0;
  }
  for (uint8_t i = 0; i < ctx->used; i++) {
    HeapOwner& o = ctx->owners[i];
    if (o.tag[0] == tag[0] && o.tag[1] == tag[1] && o.tag[2] == tag[2]) {
      o.bytes += block.size;
      o.blocks++;
      if (block.size > o.largest) o.largest = block.size;
      return true;
    }
  }
  if (ctx->used < HEAP_LOW_OWNERS) {
    HeapOwner& o = ctx->owners[ctx->used++];
    memcpy(o.tag, tag, sizeof(tag));
    o.bytes = block.size;
    o.blocks = 1;
    o.largest = block.size;
    return true;
  }
  // Full: the table filled in address order with small owners and 130 KB went to "other"
  // (2026092611). Evict the smallest owner when this block alone is bigger than it.
  uint8_t smallest = 0;
  for (uint8_t i = 1; i < ctx->used; i++) {
    if (ctx->owners[i].bytes < ctx->owners[smallest].bytes) smallest = i;
  }
  HeapOwner& victim = ctx->owners[smallest];
  if (block.size > victim.bytes) {
    ctx->overflowBytes += victim.bytes;
    ctx->overflowBlocks += victim.blocks;
    memcpy(victim.tag, tag, sizeof(tag));
    victim.bytes = block.size;
    victim.blocks = 1;
    victim.largest = block.size;
  } else {
    ctx->overflowBytes += block.size;
    ctx->overflowBlocks++;
  }
  return true;
}

constexpr uint8_t HEAP_LOW_TOP = 20;
struct HeapLowSlot {
  const char* path;
  uint32_t ms;
  uint32_t minFree;
  uint32_t freeNow;
  uint32_t maxNow;
  char in[20];
  char after[20];
  uint32_t usedBytes;
  uint32_t freeBytes;
  uint32_t largestFree;
  uint32_t otherBytes;
  uint16_t otherBlocks;
  uint8_t count;
  HeapOwner top[HEAP_LOW_TOP];
  uint32_t lowestFreeNow;  // this slot re-snapshots only when the heap is 512 B lower still
  bool pending;
};
// [0] the global low-water mark (any phase: in practice the anti-aliasing page render);
// [1] the chapter build's page boundaries, which never set the global low once a render has.
HeapLowSlot heapLowSlots[2] = {{"/heap-low.txt"}, {"/heap-low-build.txt"}};
std::atomic<bool> heapLowBusy{false};

void snapshotHeapLowInto(HeapLowSlot& slot, const char* in, const char* after, const uint32_t minFree,
                         const uint32_t freeNow) {
  bool expected = false;
  if (!heapLowBusy.compare_exchange_strong(expected, true)) return;
  memset(&heapLow, 0, sizeof(heapLow));
  heap_caps_walk(MALLOC_CAP_8BIT, heapLowRecord, &heapLow);
  std::sort(heapLow.owners, heapLow.owners + heapLow.used,
            [](const HeapOwner& a, const HeapOwner& b) { return a.bytes > b.bytes; });
  slot.ms = millis();
  slot.minFree = minFree;
  slot.freeNow = freeNow;
  slot.maxNow = ESP.getMaxAllocHeap();
  snprintf(slot.in, sizeof(slot.in), "%s", in ? in : "?");
  snprintf(slot.after, sizeof(slot.after), "%s", after ? after : "?");
  slot.usedBytes = heapLow.usedBytes;
  slot.freeBytes = heapLow.freeBytes;
  slot.largestFree = heapLow.largestFree;
  slot.count = heapLow.used < HEAP_LOW_TOP ? heapLow.used : HEAP_LOW_TOP;
  memcpy(slot.top, heapLow.owners, sizeof(HeapOwner) * slot.count);
  slot.otherBytes = heapLow.overflowBytes;
  slot.otherBlocks = heapLow.overflowBlocks;
  for (uint8_t i = slot.count; i < heapLow.used; i++) {
    slot.otherBytes += heapLow.owners[i].bytes;
    slot.otherBlocks += heapLow.owners[i].blocks;
  }
  slot.lowestFreeNow = freeNow;
  slot.pending = true;
  heapLowBusy.store(false);
}

void snapshotHeapLow(const char* in, const char* after, const uint32_t minFree, const uint32_t freeNow) {
  snapshotHeapLowInto(heapLowSlots[0], in, after, minFree, freeNow);
}

void writeHeapLowIfPending() {
  for (HeapLowSlot& slot : heapLowSlots) {
    if (!slot.pending) continue;
    bool expected = false;
    if (!heapLowBusy.compare_exchange_strong(expected, true)) return;
    slot.pending = false;
    HalFile file;
    if (Storage.openFileForWrite("DIAG", slot.path, file)) {
      char line[256];
      int n = snprintf(line, sizeof(line),
                       "# build=" OST_BUILD_ID
                       " at_ms=%lu in=%s after=%s min=%lu now=%lu max=%lu\n"
                       "# used=%lu free=%lu largest_free=%lu other=%u/%luB\n",
                       static_cast<unsigned long>(slot.ms), slot.in, slot.after,
                       static_cast<unsigned long>(slot.minFree), static_cast<unsigned long>(slot.freeNow),
                       static_cast<unsigned long>(slot.maxNow), static_cast<unsigned long>(slot.usedBytes),
                       static_cast<unsigned long>(slot.freeBytes), static_cast<unsigned long>(slot.largestFree),
                       static_cast<unsigned>(slot.otherBlocks), static_cast<unsigned long>(slot.otherBytes));
      if (n > 0)
        file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(std::min<int>(n, sizeof(line) - 1)));
      for (uint8_t i = 0; i < slot.count; i++) {
        const HeapOwner& o = slot.top[i];
        n = snprintf(line, sizeof(line), "%6lu B %4u blk max %5lu by=0x%08lx<0x%08lx<0x%08lx\n",
                     static_cast<unsigned long>(o.bytes), static_cast<unsigned>(o.blocks),
                     static_cast<unsigned long>(o.largest), static_cast<unsigned long>(o.tag[0]),
                     static_cast<unsigned long>(o.tag[1]), static_cast<unsigned long>(o.tag[2]));
        if (n > 0)
          file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(std::min<int>(n, sizeof(line) - 1)));
      }
    }
    heapLowBusy.store(false);
  }
}

// Chapter-build page boundary: snapshot into the build slot whenever the heap is lower than at
// any earlier boundary (by 512 B), independent of the global low-water mark.
void snapshotBuildLowIfLower(const char* point) {
  const uint32_t freeNow = ESP.getFreeHeap();
  HeapLowSlot& slot = heapLowSlots[1];
  if (freeNow >= HEAP_LOW_SNAPSHOT_BELOW) return;
  if (slot.lowestFreeNow != 0 && freeNow + HEAP_MIN_STEP > slot.lowestFreeNow) return;
  snapshotHeapLowInto(slot, point, heapLastPoint, ESP.getMinFreeHeap(), freeNow);
}
}  // namespace

void InputDiag::snapshotHeapOwnersIfLower(const char* in, const char* after) {
  const uint32_t freeNow = ESP.getFreeHeap();
  HeapLowSlot& slot = heapLowSlots[0];
  if (slot.lowestFreeNow != 0 && freeNow + HEAP_MIN_STEP > slot.lowestFreeNow) return;
  snapshotHeapLowInto(slot, in, after, ESP.getMinFreeHeap(), freeNow);
}

void InputDiag::dumpHeapMap(const char* label) {
  static bool bootWritten = false;
  constexpr uint16_t CAPACITY = 360;  // 360 x 40 B = 14.4 KB, freed before the file is closed
  const uint32_t freeBefore = ESP.getFreeHeap();
  const uint32_t maxBefore = ESP.getMaxAllocHeap();
  auto* recs = static_cast<HeapBlockRec*>(malloc(sizeof(HeapBlockRec) * CAPACITY));
  if (recs == nullptr) return;
  HeapWalkCtx ctx{};
  ctx.recs = recs;
  ctx.capacity = CAPACITY;
  heap_caps_walk(MALLOC_CAP_8BIT, heapWalkRecord, &ctx);

  // The web dump gets a file of its own: returning to Home dumps again and would overwrite it.
  const bool web = label != nullptr && strncmp(label, "web", 3) == 0;
  const char* path = web ? "/heap-map-web.txt" : bootWritten ? "/heap-map.txt" : "/heap-map-boot.txt";
  if (!web) bootWritten = true;
  HalFile file;
  if (Storage.openFileForWrite("DIAG", path, file)) {
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "# %s build=" OST_BUILD_ID
                     " uptime_ms=%lu free=%lu max=%lu (before this dump's own %u B array"
                     " at 0x%08lx)\n# used=%lu free=%lu small_used=%lu/%luB small_free=%lu/%luB dropped=%lu\n",
                     label ? label : "?", millis(), static_cast<unsigned long>(freeBefore),
                     static_cast<unsigned long>(maxBefore), static_cast<unsigned>(sizeof(HeapBlockRec) * CAPACITY),
                     static_cast<unsigned long>(reinterpret_cast<uint32_t>(recs)),
                     static_cast<unsigned long>(ctx.usedBytes), static_cast<unsigned long>(ctx.freeBytes),
                     static_cast<unsigned long>(ctx.smallUsedCount), static_cast<unsigned long>(ctx.smallUsedBytes),
                     static_cast<unsigned long>(ctx.smallFreeCount), static_cast<unsigned long>(ctx.smallFreeBytes),
                     static_cast<unsigned long>(ctx.dropped));
    if (n > 0)
      file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(std::min<int>(n, sizeof(line) - 1)));
    // Tasks: the TCB is a heap block of its own and the stack another, so name both here.
    {
      constexpr UBaseType_t MAX_TASKS = 16;
      TaskStatus_t tasks[MAX_TASKS];
      const UBaseType_t taskCount = uxTaskGetSystemState(tasks, MAX_TASKS, nullptr);
      for (UBaseType_t t = 0; t < taskCount; t++) {
        n = snprintf(line, sizeof(line), "T %-16s tcb=0x%08lx stack_base=0x%08lx free_min=%u prio=%u\n",
                     tasks[t].pcTaskName, static_cast<unsigned long>(reinterpret_cast<uint32_t>(tasks[t].xHandle)),
                     static_cast<unsigned long>(reinterpret_cast<uint32_t>(tasks[t].pxStackBase)),
                     static_cast<unsigned>(tasks[t].usStackHighWaterMark),
                     static_cast<unsigned>(tasks[t].uxCurrentPriority));
        if (n > 0)
          file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(std::min<int>(n, sizeof(line) - 1)));
      }
    }
    for (uint16_t i = 0; i < ctx.count; i++) {
      const HeapBlockRec& r = recs[i];
      n = snprintf(line, sizeof(line), "%c 0x%08lx %6lu", r.used ? 'U' : 'F', static_cast<unsigned long>(r.addr),
                   static_cast<unsigned long>(r.size));
      if (r.used) {
        n += snprintf(line + n, sizeof(line) - n, " ");
        for (size_t k = 0; k < sizeof(r.head); k++) n += snprintf(line + n, sizeof(line) - n, "%02x", r.head[k]);
        n += snprintf(line + n, sizeof(line) - n, " |");
        for (size_t k = 0; k < sizeof(r.head); k++) {
          const char c = static_cast<char>(r.head[k]);
          line[n++] = (c >= 0x20 && c < 0x7f) ? c : '.';
        }
        line[n++] = '|';
        if (looksLikeCode(r.tag[0])) {
          n += snprintf(line + n, sizeof(line) - n, " by=0x%08lx<0x%08lx<0x%08lx", static_cast<unsigned long>(r.tag[0]),
                        static_cast<unsigned long>(r.tag[1]), static_cast<unsigned long>(r.tag[2]));
        }
      }
      line[n++] = '\n';
      file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(n));
    }
  }
  free(recs);
}

namespace {
// Who creates FreeRTOS mutexes, and when. The Home heap after reading holds 104-byte queue
// blocks (a mutex's control block) created mid-book and left inside the large free region; the
// linker routes every xQueueCreateMutex through the wrapper below (-Wl,--wrap in the diag env),
// and the caller's address names the owner via addr2line on the ELF.
constexpr uint8_t MUTEX_EVENTS = 12;
struct MutexEvent {
  uint32_t ms;
  uint32_t caller;
  uint32_t handle;
  uint8_t type;
};
MutexEvent mutexEvents[MUTEX_EVENTS] = {};
uint32_t mutexEventTotal = 0;
}  // namespace

extern "C" {
// newlib's static locks are created on first acquire (lock_init_generic), so a lock first taken
// mid-book puts its mutex in the middle of the heap. The caller of the acquire that finds the
// lock still zero names the newlib function (localtime, stdio, ...). type 0xF0 / 0xF1.
void __real__lock_acquire(_lock_t* lock);
void __real__lock_acquire_recursive(_lock_t* lock);
static void noteLockInit(_lock_t* lock, const uint8_t type, void* ra) {
  if (lock == nullptr || *lock != 0) return;
  MutexEvent& e = mutexEvents[mutexEventTotal % MUTEX_EVENTS];
  // Tick count, not millis(): newlib takes its locks before the timer service is up.
  e.ms = static_cast<uint32_t>(xTaskGetTickCount()) * portTICK_PERIOD_MS;
  e.caller = reinterpret_cast<uint32_t>(ra);
  e.handle = reinterpret_cast<uint32_t>(lock);
  e.type = type;
  mutexEventTotal++;
}
void __wrap__lock_acquire(_lock_t* lock) {
  noteLockInit(lock, 0xF0, __builtin_return_address(0));
  __real__lock_acquire(lock);
}
void __wrap__lock_acquire_recursive(_lock_t* lock) {
  noteLockInit(lock, 0xF1, __builtin_return_address(0));
  __real__lock_acquire_recursive(lock);
}
QueueHandle_t __real_xQueueGenericCreate(UBaseType_t len, UBaseType_t itemSize, uint8_t ucQueueType);
// Binary/counting semaphores and plain queues come through here (mutexes do not: xQueueCreateMutex
// calls it inside queue.c, past the linker's reach). Logged in the same ring, type | 0x80.
QueueHandle_t __wrap_xQueueGenericCreate(const UBaseType_t len, const UBaseType_t itemSize, const uint8_t ucQueueType) {
  QueueHandle_t handle = __real_xQueueGenericCreate(len, itemSize, ucQueueType);
  MutexEvent& e = mutexEvents[mutexEventTotal % MUTEX_EVENTS];
  e.ms = millis();
  e.caller = reinterpret_cast<uint32_t>(__builtin_return_address(0));
  e.handle = reinterpret_cast<uint32_t>(handle);
  e.type = static_cast<uint8_t>(ucQueueType | 0x80);
  mutexEventTotal++;
  return handle;
}
QueueHandle_t __real_xQueueCreateMutex(uint8_t ucQueueType);
QueueHandle_t __wrap_xQueueCreateMutex(const uint8_t ucQueueType) {
  QueueHandle_t handle = __real_xQueueCreateMutex(ucQueueType);
  // std::mutex creates and destroys thousands of these while reading (pthread_mutex_init);
  // they drowned the ring, so only the other creators are kept.
  const uint32_t caller = reinterpret_cast<uint32_t>(__builtin_return_address(0));
  const uint32_t pthreadInit = reinterpret_cast<uint32_t>(&pthread_mutex_init);
  if (caller >= pthreadInit && caller < pthreadInit + 0x100) return handle;
  MutexEvent& e = mutexEvents[mutexEventTotal % MUTEX_EVENTS];
  e.ms = millis();
  e.caller = reinterpret_cast<uint32_t>(__builtin_return_address(0));
  e.handle = reinterpret_cast<uint32_t>(handle);
  e.type = ucQueueType;
  mutexEventTotal++;
  return handle;
}
}

void InputDiag::notePoint(const char* tag) { checkHeapMin(tag ? tag : "?"); }

void InputDiag::noteImageEvent(const char* line) {
  checkHeapMin("img", line);
  if (!line) return;
  snprintf(imgEvents[imgEventCount % IMG_EVENT_COUNT], sizeof(imgEvents[0]), "%s free=%u max=%u", line,
           static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
  imgEventCount++;

  // Same rewrite-per-event scheme as noteOpenStage: build holds RenderLock, the periodic
  // flush never runs there, and a crash must not lose the trail.
  HalFile f;
  if (Storage.openFileForWrite("DIAG", "/image-diag.txt", f)) {
    const uint8_t n = imgEventCount < IMG_EVENT_COUNT ? imgEventCount : IMG_EVENT_COUNT;
    const uint8_t start = imgEventCount < IMG_EVENT_COUNT ? 0 : imgEventCount % IMG_EVENT_COUNT;
    for (uint8_t i = 0; i < n; i++) {
      const char* e = imgEvents[(start + i) % IMG_EVENT_COUNT];
      f.write(reinterpret_cast<const uint8_t*>(e), strlen(e));
      f.write(reinterpret_cast<const uint8_t*>("\n"), 1);
    }
  }
}

void InputDiag::noteScanOutcome(const uint32_t scanBytes, const uint8_t scanFonts, const uint32_t prewarmEntryFails,
                                const uint32_t scanFontOverflows) {
  scanFontOverflowTotal = scanFontOverflows;
  scanLastBytes = scanBytes;
  scanLastFonts = scanFonts;
  if (scanBytes == 0) scanZeroCount++;
  prewarmEntryFailsTotal = prewarmEntryFails;
}

void InputDiag::notePageRender(const unsigned long prewarmMs, const unsigned long drawMs,
                               const unsigned long displayMs) {
  pageRenderPrewarmMs = static_cast<uint32_t>(prewarmMs);
  pageRenderDrawMs = static_cast<uint32_t>(drawMs);
  pageRenderDisplayMs = static_cast<uint32_t>(displayMs);
  if (pageRenderPrewarmMs > pageRenderPrewarmMaxMs) pageRenderPrewarmMaxMs = pageRenderPrewarmMs;
  if (pageRenderDrawMs > pageRenderDrawMaxMs) pageRenderDrawMaxMs = pageRenderDrawMs;
  if (pageRenderDisplayMs > pageRenderDisplayMaxMs) pageRenderDisplayMaxMs = pageRenderDisplayMs;
}

void InputDiag::notePageDrawParts(const unsigned long blocksMs, const unsigned long statusBarMs) {
  pageBlocksMs = static_cast<uint32_t>(blocksMs);
  pageStatusBarMs = static_cast<uint32_t>(statusBarMs);
}

void InputDiag::noteVerticalRender(const unsigned long bodyMs, const unsigned long bodyCells,
                                   const unsigned long rubyMeasureMs, const unsigned long rubyDrawMs,
                                   const unsigned long rubyGroups) {
  vertBodyMs = static_cast<uint32_t>(bodyMs);
  vertBodyCells = static_cast<uint32_t>(bodyCells);
  vertRubyMeasureMs = static_cast<uint32_t>(rubyMeasureMs);
  vertRubyDrawMs = static_cast<uint32_t>(rubyDrawMs);
  vertRubyGroups = static_cast<uint32_t>(rubyGroups);
}

void InputDiag::noteGrayscaleSplit(const unsigned long lsbMs, const unsigned long lsbGlyphs,
                                   const unsigned long lsbSdMs, const unsigned long lsbSdDraws,
                                   const unsigned long msbMs, const unsigned long msbGlyphs,
                                   const unsigned long msbSdMs, const unsigned long msbSdDraws) {
  if (static_cast<uint32_t>(lsbMs) <= aaWorstLsbMs) return;
  // Arms noteGrayscalePhases, which is called immediately after with the same page's numbers:
  // the phases only mean anything next to the worst page's totals, and the worst page is rarely
  // the last one rendered.
  aaWorstArmed = true;
  aaWorstLsbMs = static_cast<uint32_t>(lsbMs);
  aaWorstAtMs = static_cast<uint32_t>(millis());
  aaWorstLsbGlyphs = static_cast<uint32_t>(lsbGlyphs);
  aaWorstLsbSdMs = static_cast<uint32_t>(lsbSdMs);
  aaWorstLsbSdDraws = static_cast<uint32_t>(lsbSdDraws);
  aaWorstMsbMs = static_cast<uint32_t>(msbMs);
  aaWorstMsbGlyphs = static_cast<uint32_t>(msbGlyphs);
  aaWorstMsbSdMs = static_cast<uint32_t>(msbSdMs);
  aaWorstMsbSdDraws = static_cast<uint32_t>(msbSdDraws);
}

void InputDiag::noteBuildChunk(const int spineIndex, const uint16_t pageCountBefore, const uint16_t pageCountAfter,
                               const unsigned long durationMs) {
  snapshotBuildLowIfLower("build");
  checkHeapMin("build");
  if (static_cast<uint32_t>(durationMs) <= buildChunkMaxMs) return;
  buildChunkMaxMs = static_cast<uint32_t>(durationMs);
  buildChunkMaxSpineIndex = spineIndex;
  buildChunkMaxPageBefore = pageCountBefore;
  buildChunkMaxPageAfter = pageCountAfter;
}

void InputDiag::noteBuildTotal(const int spineIndex, const unsigned long totalMs, const int chunkCount) {
  if (static_cast<uint32_t>(totalMs) <= buildTotalMaxMs) return;
  buildTotalMaxMs = static_cast<uint32_t>(totalMs);
  buildTotalMaxSpineIndex = spineIndex;
  buildTotalMaxChunkCount = chunkCount;
}

void InputDiag::noteBuildHeadroom(const uint32_t freeHeap, const uint32_t maxAlloc, const uint32_t words) {
  if (words > buildHeadroomMaxWords) buildHeadroomMaxWords = words;
  if (freeHeap >= buildHeadroomMinFree) return;
  buildHeadroomMinFree = freeHeap;
  buildHeadroomMinMaxAlloc = maxAlloc;
  buildHeadroomMinWords = words;
}

// Newest last, so a run of the same script reads in the order the page drew it.
void formatGlyphMisses(char* out, const size_t outSize) {
  out[0] = '\0';
  size_t off = 0;
  const uint32_t shown = glyphMissTotal < GLYPH_MISS_EVENTS ? glyphMissTotal : GLYPH_MISS_EVENTS;
  for (uint32_t i = 0; i < shown && off < outSize; i++) {
    const auto& e = glyphMissEvents[(glyphMissTotal - shown + i) % GLYPH_MISS_EVENTS];
    const int n = snprintf(out + off, outSize - off, "%sU+%04X/%u", i ? " " : "", e.codepoint, e.style);
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
}

void InputDiag::noteGlyphMiss(const uint32_t codepoint, const uint8_t style) {
  auto& ev = glyphMissEvents[glyphMissTotal % GLYPH_MISS_EVENTS];
  ev.codepoint = codepoint;
  ev.style = style;
  glyphMissTotal++;
}

void InputDiag::noteFontChoice(const char* path, const uint8_t styles, const uint8_t advanceY, const uint32_t glyphs,
                               const uint32_t residentBytes, const bool flash, const uint32_t flashBytes,
                               const uint8_t scaleNum, const uint8_t scaleDen) {
  const char* name = path;
  for (const char* p = path; *p; p++) {
    if (*p == '/' || *p == '\\') name = p + 1;
  }
  strncpy(fontName, name, sizeof(fontName) - 1);
  fontName[sizeof(fontName) - 1] = '\0';
  fontStyles = styles;
  fontAdvanceY = advanceY;
  fontGlyphs = glyphs;
  fontResidentBytes = residentBytes;
  fontFromFlash = flash;
  fontFlashBytes = flashBytes;
  fontScaleNum = scaleNum;
  fontScaleDen = scaleDen;
}

void InputDiag::notePrewarmBudget(const uint32_t budgetGlyphs, const uint32_t wantedGlyphs, const uint32_t freeHeap) {
  // The budget only means something when the page actually filled it: an easy page stops well
  // short and its budget says nothing about how tight the heap was.
  if (wantedGlyphs >= budgetGlyphs) prewarmBudgetClips++;
  if (budgetGlyphs < prewarmBudgetMin) {
    prewarmBudgetMin = budgetGlyphs;
    prewarmBudgetMinWanted = wantedGlyphs;
    prewarmBudgetMinFree = freeHeap;
  }
}

void InputDiag::noteSdClock(const uint32_t hz) { sdClockHz = hz; }

void InputDiag::noteFontCopy(const char* line) {
  checkHeapMin("fontcopy");
  char* slot = fontCopyEvents[fontCopyTotal % FONT_COPY_EVENTS];
  snprintf(slot, sizeof(fontCopyEvents[0]), "@%lu %s", millis(), line);
  fontCopyTotal++;
}

void InputDiag::noteVerticalLayout(const uint16_t cell, const uint16_t pitch, const uint16_t rubyReserve,
                                   const uint16_t viewportWidth, const uint16_t viewportHeight) {
  vertCell = cell;
  vertPitch = pitch;
  vertRubyReserve = rubyReserve;
  vertViewportW = viewportWidth;
  vertViewportH = viewportHeight;
}

void InputDiag::noteFontVariant(const uint8_t pointSize, const bool loaded, const uint32_t maxAlloc) {
  (loaded ? variantLoads : variantSkips)++;
  (loaded ? variantLastLoaded : variantLastSkipped) = pointSize;
  variantMinMaxAlloc = std::min(variantMinMaxAlloc, maxAlloc);
}

void InputDiag::noteLayoutGiveUp(const uint8_t kind, const uint32_t tokens) {
  checkHeapMin("giveup");
  layoutGiveUps++;
  layoutGiveUpKind = kind;
  layoutGiveUpTokens = tokens;
  layoutGiveUpFree = ESP.getFreeHeap();
  layoutGiveUpMaxAlloc = ESP.getMaxAllocHeap();
}

void InputDiag::noteRefreshWait(const unsigned long ms) {
  aaRefreshWaitMs = static_cast<uint32_t>(ms);
  if (aaRefreshWaitMs > aaRefreshWaitMaxMs) aaRefreshWaitMaxMs = aaRefreshWaitMs;
}

void InputDiag::noteGrayscalePhases(const unsigned long lsbDrawMs, const unsigned long lsbPushMs,
                                    const unsigned long msbDrawMs, const unsigned long msbPushMs) {
  if (!aaWorstArmed) return;
  aaWorstArmed = false;
  aaLsbDrawMs = static_cast<uint32_t>(lsbDrawMs);
  aaLsbPushMs = static_cast<uint32_t>(lsbPushMs);
  aaMsbDrawMs = static_cast<uint32_t>(msbDrawMs);
  aaMsbPushMs = static_cast<uint32_t>(msbPushMs);
}

void InputDiag::noteBuildPageWrite(const unsigned long ms) {
  snapshotBuildLowIfLower("pagewrite");
  checkHeapMin("pagewrite");
  buildPageWrites++;
  buildPageWriteMs += static_cast<uint32_t>(ms);
}

void InputDiag::noteBuildFontWork(const uint32_t calls, const uint32_t ms, const uint32_t tableMax,
                                  const uint32_t tableLimit, const uint32_t fullSkips) {
  buildFontCalls = calls;
  buildFontMs = ms;
  buildFontTableMax = tableMax;
  buildFontTableLimit = tableLimit;
  buildFontFullSkips = fullSkips;
}

void InputDiag::noteBuildAdvanceOnly(const uint32_t calls, const uint32_t sdReads, const uint32_t ms) {
  buildAdvOnlyCalls = calls;
  buildAdvOnlySdReads = sdReads;
  buildAdvOnlyMs = ms;
}

void InputDiag::noteLookaheadStart() { lookaheadStarts++; }

void InputDiag::noteLookaheadRelease() { lookaheadReleases++; }

void InputDiag::noteAaAborted() { aaAborts++; }

void InputDiag::noteLookaheadChunk(const int spineIndex, const uint16_t pagesBuilt, const unsigned long durationMs,
                                   const bool completed) {
  checkHeapMin("lookahead");
  lookaheadTicks++;
  lookaheadPages += pagesBuilt;
  lookaheadTotalMs += static_cast<uint32_t>(durationMs);
  if (completed) lookaheadCompletions++;
  if (static_cast<uint32_t>(durationMs) > lookaheadChunkMaxMs) {
    lookaheadChunkMaxMs = static_cast<uint32_t>(durationMs);
    lookaheadChunkMaxSpineIndex = spineIndex;
    lookaheadChunkMaxMhz = getCpuFrequencyMhz();
  }
}

void InputDiag::noteUiPrewarmFailure() {
  uiPrewarmFailCount++;
  const uint32_t maxAlloc = ESP.getMaxAllocHeap();
  if (uiPrewarmFailMinAlloc == 0 || maxAlloc < uiPrewarmFailMinAlloc) {
    uiPrewarmFailMinAlloc = maxAlloc;
  }
}

void InputDiag::captureLogs(const char* reason, const bool failure) {
  // Keep the first capture. A failure often cascades, and the earliest report is the one that
  // still names the original cause -- except that a failure outranks an informational capture
  // waiting to be written: a slow render taken seconds earlier used to keep a build failure's
  // own log ring from ever reaching the card.
  if (capturedLogsPending && !(failure && !capturedLogsIsFailure)) return;
  const std::string logs = getLastLogs();
  // The glyph misses as they stood at this moment: on a slow render they name the characters
  // the page had to fetch one at a time, which the periodic report (written later, usually from
  // another screen) no longer holds.
  char glyphMissBuf[GLYPH_MISS_EVENTS * 12] = "";
  formatGlyphMisses(glyphMissBuf, sizeof(glyphMissBuf));
  const int len = snprintf(capturedLogs, sizeof(capturedLogs),
                           "build=" OST_BUILD_ID "\nreason=%s\nuptime_ms=%lu\nglyph_miss=%u last=%s\n\n%s",
                           reason ? reason : "?", millis(), glyphMissTotal, glyphMissBuf, logs.c_str());
  if (len <= 0) return;
  capturedLogsPending = true;
  capturedLogsIsFailure = failure;
}

void InputDiag::flushNow() {
  // Failure paths only. The interval exists so routine flushes stay out of the intervals being
  // measured; a build that just failed has nothing left to measure and may not reach the next one.
  lastFlushAt = millis() - FLUSH_INTERVAL_MS;
  flush(false);
}

void InputDiag::flush(const bool inputActive) {
  const unsigned long now = millis();
  if (now - lastFlushAt < FLUSH_INTERVAL_MS) {
    return;
  }
  // Never write while a press is in flight, or while a render holds the storage mutex: the SD access
  // would land inside the very interval this is measuring, or block behind a font read.
  if (inputActive || RenderLock::peek()) {
    return;
  }
  lastFlushAt = now;
  writeHeapLowIfPending();

  // The first write of a boot destroys the previous session's trail -- which,
  // after a crash, is the only record of how the heap got to where it died
  // (crash_report.txt carries the stack, not the approach). Set the old file
  // aside once per boot so a post-mortem still has the render_log heap series.
  static bool previousPreserved = false;
  if (!previousPreserved) {
    previousPreserved = true;
    Storage.remove("/input-diag.prev.txt");
    Storage.rename(DIAG_PATH, "/input-diag.prev.txt");
  }

  // Newest first: caller@ms free=KB g=glyphs s=style m=metadataOnly.
  char miniFreeBuf[4 * 64] = "";  // room for 16-digit addresses on a 64-bit host
  uint32_t miniFreeTotal = 0;
  {
    const auto* ev = SdCardFont::miniFreeEvents(miniFreeTotal);
    size_t off = 0;
    const uint32_t shown = miniFreeTotal < SdCardFont::MINI_FREE_EVENTS ? miniFreeTotal : SdCardFont::MINI_FREE_EVENTS;
    for (uint32_t i = 0; i < shown && off < sizeof(miniFreeBuf); i++) {
      const auto& e = ev[(miniFreeTotal - 1 - i) % SdCardFont::MINI_FREE_EVENTS];
      const int n =
          snprintf(miniFreeBuf + off, sizeof(miniFreeBuf) - off, "%s0x%08" PRIxPTR "@%u free=%uK g=%u s=%u m=%d",
                   i ? " | " : "", e.caller, e.ms, e.freeHeap / 1024, e.glyphs, e.style, e.metadataOnly ? 1 : 0);
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }

  char glyphMissBuf[GLYPH_MISS_EVENTS * 12] = "";
  formatGlyphMisses(glyphMissBuf, sizeof(glyphMissBuf));

  HalFile file;
  if (!Storage.openFileForWrite("DIAG", DIAG_PATH, file)) {
    return;
  }

  int len = snprintf(
      reportBuf, sizeof(reportBuf),
      // First line, because every question asked of this file starts with which build wrote it.
      // A diagnostic read against the wrong firmware costs more than the run it came from, and
      // the commit alone cannot tell two builds apart while the tree has uncommitted changes.
      "build=" OST_BUILD_ID "  version=" CROSSPOINT_VERSION
      "\n"
      "uptime_ms=%lu\n"
      "cpu_mhz_now=%u\n"
      "cpu_mhz_min=%u\n"
      "poll_gap_max_fullspeed_ms=%u\n"
      "poll_gap_max_lowpower_ms=%u\n"
      "samples_lowpower=%u\n"
      "debounce_episodes=%u\n"
      "committed_edges=%u\n"
      "render_last_ms=%u\n"
      "render_max_ms=%u (%s) at=%u\n"
      "render_count=%u\n"
      "heap_free=%u\n"
      "heap_min_free=%u\n"
      "heap_max_alloc=%u\n"
      "page_prewarm_ms=%u (max %u)\n"
      "page_draw_ms=%u (max %u)\n"
      "page_display_ms=%u (max %u)\n"
      "page_blocks_ms=%u\n"
      "page_statusbar_ms=%u\n"
      "aa_worst_lsb_ms=%u glyphs=%u sd_ms=%u sd_draws=%u at=%u\n"
      "aa_worst_msb_ms=%u glyphs=%u sd_ms=%u sd_draws=%u\n"
      "vert_body_ms=%u cells=%u\n"
      "vert_ruby_measure_ms=%u\n"
      "vert_ruby_draw_ms=%u groups=%u\n"
      "build_chunk_max_ms=%u spine=%d pages=%u..%u\n"
      "build_total_max_ms=%u spine=%d chunks=%d\n"
      "build_headroom_min=%u max_alloc_then=%u words_then=%u words_max=%u\n"
      "lookahead=starts %u done %u ticks %u pages %u total_ms %u chunk_max_ms %u (spine %d at %u MHz) font_releases "
      "%u\n"
      "mini_free=%u last=%s\n"
      "aa_aborts=%u\n"
      "ui_prewarm_fail=%u (max_alloc_then=%u)\n"
      "glyph_ondemand_last=%u max=%u (%s)\n"
      "glyph_rebuild_last=%u max=%u (%s) total_ms=%u\n"
      "page_scan_last=%ub/%uf zero=%u prewarm_entry_fails=%u font_slots_lost=%u\n"
      "glyph_miss=%u last=%s\n"
      "font=%s styles=%u advY=%u glyphs=%u resident=%u src=%s flash_kb=%u scale=%u/%u\n"
      "prewarm_budget_min=%u wanted_then=%u free_then=%u clips=%u\n"
      "sd_clock_hz=%u\n",
      now, getCpuFrequencyMhz(), cpuMhzMin, pollGapMaxFullMs, pollGapMaxLowMs, samplesLowPower, debounceEpisodes,
      committedEdges, renderLastMs, renderMaxMs, renderMaxName, renderMaxAtMs, renderCount, ESP.getFreeHeap(),
      ESP.getMinFreeHeap(), ESP.getMaxAllocHeap(), pageRenderPrewarmMs, pageRenderPrewarmMaxMs, pageRenderDrawMs,
      pageRenderDrawMaxMs, pageRenderDisplayMs, pageRenderDisplayMaxMs, pageBlocksMs, pageStatusBarMs, aaWorstLsbMs,
      aaWorstLsbGlyphs, aaWorstLsbSdMs, aaWorstLsbSdDraws, aaWorstAtMs, aaWorstMsbMs, aaWorstMsbGlyphs, aaWorstMsbSdMs,
      aaWorstMsbSdDraws, vertBodyMs, vertBodyCells, vertRubyMeasureMs, vertRubyDrawMs, vertRubyGroups, buildChunkMaxMs,
      buildChunkMaxSpineIndex, buildChunkMaxPageBefore, buildChunkMaxPageAfter, buildTotalMaxMs,
      buildTotalMaxSpineIndex, buildTotalMaxChunkCount, buildHeadroomMinFree == UINT32_MAX ? 0 : buildHeadroomMinFree,
      buildHeadroomMinMaxAlloc, buildHeadroomMinWords, buildHeadroomMaxWords, lookaheadStarts, lookaheadCompletions,
      lookaheadTicks, lookaheadPages, lookaheadTotalMs, lookaheadChunkMaxMs, lookaheadChunkMaxSpineIndex,
      lookaheadChunkMaxMhz, lookaheadReleases, miniFreeTotal, miniFreeBuf, aaAborts, uiPrewarmFailCount,
      uiPrewarmFailMinAlloc, onDemandGlyphsLast, onDemandGlyphsMax, onDemandGlyphsMaxName, miniRebuildsLast,
      miniRebuildsMax, miniRebuildsMaxName, miniRebuildMsTotal, scanLastBytes, scanLastFonts, scanZeroCount,
      prewarmEntryFailsTotal, scanFontOverflowTotal, glyphMissTotal, glyphMissBuf, fontName, fontStyles, fontAdvanceY,
      fontGlyphs, fontResidentBytes, fontFromFlash ? "flash" : "sd", fontFlashBytes / 1024, fontScaleNum, fontScaleDen,
      prewarmBudgetMin == UINT32_MAX ? 0 : prewarmBudgetMin, prewarmBudgetMinWanted, prewarmBudgetMinFree,
      prewarmBudgetClips, sdClockHz);
  writeReportPart(file, len);

  len = snprintf(reportBuf, sizeof(reportBuf),
                 "font_copy=%s | %s | %s\n"
                 "vert_layout=cell %u pitch %u ruby_reserve %u viewport %ux%u -> %u cols\n"
                 "font_variant=loaded %u (last %upt) skipped %u (last %upt) min_max_alloc=%u\n"
                 "layout_giveup=%u last=kind%u tokens=%u free=%u max=%u\n"
                 "aa_refresh_wait=%ums (max %ums)\n"
                 "aa_phases=lsb draw %ums push %ums | msb draw %ums push %ums\n"
                 "build_page_write=%u pages %ums\n"
                 "build_font=%u calls %ums table %u/%u full_skips %u\n"
                 "build_adv_only=%u calls %u sd %ums\n"
                 "ui_prewarm_heap_max=%d\n"
                 "list_band=y%d+h%d row%d -> %d rows (screen %d)\n",
                 fontCopyEvents[fontCopyTotal >= FONT_COPY_EVENTS ? fontCopyTotal % FONT_COPY_EVENTS : 0],
                 fontCopyEvents[fontCopyTotal >= FONT_COPY_EVENTS ? (fontCopyTotal + 1) % FONT_COPY_EVENTS : 1],
                 fontCopyEvents[fontCopyTotal >= FONT_COPY_EVENTS ? (fontCopyTotal + 2) % FONT_COPY_EVENTS : 2],
                 vertCell, vertPitch, vertRubyReserve, vertViewportW, vertViewportH,
                 (vertPitch > 0 && vertViewportW > vertRubyReserve + vertCell)
                     ? static_cast<unsigned>((vertViewportW - vertRubyReserve - vertCell) / vertPitch + 1)
                     : 0u,
                 variantLoads, variantLastLoaded, variantSkips, variantLastSkipped,
                 variantMinMaxAlloc == UINT32_MAX ? 0 : variantMinMaxAlloc, layoutGiveUps, layoutGiveUpKind,
                 layoutGiveUpTokens, layoutGiveUpFree, layoutGiveUpMaxAlloc, aaRefreshWaitMs, aaRefreshWaitMaxMs,
                 aaLsbDrawMs, aaLsbPushMs, aaMsbDrawMs, aaMsbPushMs, buildPageWrites, buildPageWriteMs, buildFontCalls,
                 buildFontMs, buildFontTableMax, buildFontTableLimit, buildFontFullSkips, buildAdvOnlyCalls,
                 buildAdvOnlySdReads, buildAdvOnlyMs, uiPrewarmHeapMax, listBandY, listBandHeight, listRowHeightPx,
                 listVisibleRowCount, listScreenHeight);
  if (len < 0) len = 0;
  if (static_cast<size_t>(len) >= sizeof(reportBuf)) len = static_cast<int>(sizeof(reportBuf) - 1);

  // Heap checkpoints across the last book open, in stage order (KB free/KB largest block).
  len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "open_heap=");
  for (uint8_t i = 0; i < OPEN_STAGE_COUNT && static_cast<size_t>(len) < sizeof(reportBuf); i++) {
    if (openStages[i].label[0] == '\0') continue;
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "%s:%u/%u ", openStages[i].label, openStages[i].freeKb,
                    openStages[i].maxAllocKb);
  }
  if (static_cast<size_t>(len) < sizeof(reportBuf)) {
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "\n");
  }

  // Heap around the last reader teardown (KB free before, free/largest block after).
  if (closeBeforeFreeKb != 0 || closeAfterFreeKb != 0) {
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "close_heap=%u -> %u/%u\n", closeBeforeFreeKb,
                    closeAfterFreeKb, closeAfterMaxKb);
  }

  // Oldest first, so the list reads in the order the renders happened.
  len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "render_log=");
  for (uint8_t i = 0; i < RENDER_LOG_SIZE && static_cast<size_t>(len) < sizeof(reportBuf); i++) {
    const RenderEntry& entry = renderLog[(renderLogNext + i) % RENDER_LOG_SIZE];
    if (entry.name[0] == '\0') continue;  // ring not full yet
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "%s:%u@%u/%u%+d r%u ", entry.name, entry.ms,
                    entry.heapFreeKb, entry.heapMaxAllocKb, entry.heapDeltaKb, entry.miniRebuilds);
  }
  if (static_cast<size_t>(len) < sizeof(reportBuf)) {
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "\n");
  }
  writeReportPart(file, len);

  // Newest first: @ms min=B in=<hook that saw it> after=<named point before> now=freeK/maxK.
  len = snprintf(reportBuf, sizeof(reportBuf), "heap_min_log=");
  {
    const uint32_t shown = heapMinEventTotal < HEAP_MIN_EVENTS ? heapMinEventTotal : HEAP_MIN_EVENTS;
    for (uint32_t i = 0; i < shown && static_cast<size_t>(len) < sizeof(reportBuf); i++) {
      const HeapMinEvent& e = heapMinEvents[(heapMinEventTotal - 1 - i) % HEAP_MIN_EVENTS];
      len +=
          snprintf(reportBuf + len, sizeof(reportBuf) - len, "%s@%lu min=%lu in=%s after=%s now=%luK/%luK",
                   i ? " | " : "", static_cast<unsigned long>(e.ms), static_cast<unsigned long>(e.minFree), e.in,
                   e.after, static_cast<unsigned long>(e.freeNow / 1024), static_cast<unsigned long>(e.maxNow / 1024));
    }
  }
  if (static_cast<size_t>(len) < sizeof(reportBuf)) {
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "\n");
  }
  writeReportPart(file, len);

  // Newest first: @ms caller=<return address> q=<queue handle> type (1 mutex, 4 recursive).
  len = snprintf(reportBuf, sizeof(reportBuf), "mutex_log=total %lu", static_cast<unsigned long>(mutexEventTotal));
  {
    const uint32_t shown = mutexEventTotal < MUTEX_EVENTS ? mutexEventTotal : MUTEX_EVENTS;
    for (uint32_t i = 0; i < shown && static_cast<size_t>(len) < sizeof(reportBuf); i++) {
      const MutexEvent& e = mutexEvents[(mutexEventTotal - 1 - i) % MUTEX_EVENTS];
      len += snprintf(reportBuf + len, sizeof(reportBuf) - len, " | @%lu caller=0x%08lx q=0x%08lx t%u",
                      static_cast<unsigned long>(e.ms), static_cast<unsigned long>(e.caller),
                      static_cast<unsigned long>(e.handle), static_cast<unsigned>(e.type));
    }
  }
  if (static_cast<size_t>(len) < sizeof(reportBuf)) {
    len += snprintf(reportBuf + len, sizeof(reportBuf) - len, "\n");
  }
  writeReportPart(file, len);
  // The notes are constant, so they go from flash straight to the card and never
  // compete with the figures above for room in reportBuf.
  file.write(reinterpret_cast<const uint8_t*>(kReportNotes), sizeof(kReportNotes) - 1);

  if (capturedLogsPending) {
    HalFile logFile;
    if (Storage.openFileForWrite("DIAG", LOG_PATH, logFile)) {
      logFile.write(capturedLogs, strnlen(capturedLogs, sizeof(capturedLogs)));
      capturedLogsPending = false;
    }
  }

  // Drop the next interval. The SD write above sits between two samples, so measuring across it
  // would report this file's own cost as the worst-case poll gap -- and it would land in the
  // low-power bucket, which is the one number the whole exercise exists to read.
  lastSampleAt = 0;
}

#endif  // INPUT_DIAG
