#pragma once

#include <cstdint>

// Serial-free input timing diagnostics.
//
// The USB-write-locked X3 units have no usable serial console, so the numbers that decide whether a
// button press can be seen at all have nowhere to go. This writes them to the SD card instead, which
// is already the only channel in and out of those devices.
//
// The quantity that matters is the interval between consecutive gpio.update() calls. InputManager
// commits a state change only once two consecutive samples agree (DEBOUNCE_DELAY = 5 ms), so a press
// shorter than that interval can land in a single sample and never produce an edge at all. At
// LOW_POWER_FREQ the idle loop delay is 50 ms and the loop body itself runs 16x slower, which is how
// menu presses went missing.
//
// Compiled out unless INPUT_DIAG is defined. Put it in platformio.local.ini (gitignored), never in a
// release build: the calls below become empty inlines the optimizer removes, so the shipped firmware
// pays nothing.
//
// The mutex log in InputDiag.cpp also needs these linker wraps in the same env, or its __real_*
// references fail to link:
//   -Wl,--wrap=xQueueCreateMutex  -Wl,--wrap=xQueueGenericCreate
//   -Wl,--wrap=_lock_acquire      -Wl,--wrap=_lock_acquire_recursive

#ifdef INPUT_DIAG
class InputDiag {
 public:
  // Once per main-loop iteration, immediately after gpio.update().
  static void sample(unsigned long nowMs, bool committedEdge, bool debouncePending);

  // One completed activity render, measured in the render task: drawing plus the panel refresh.
  // The panel refresh is a fixed few hundred ms, so anything well above that is drawing -- which on
  // a screen full of SD-card CJK glyphs means card reads, not pixels.
  //
  // The activity name is recorded per render because a running maximum cannot say *which* render was
  // slow, and on a screen whose glyph cache warms on first use the first render and the tenth are
  // different questions.
  // Free heap at the top of a render, for the consumption figure noteRender() reports. Paired so
  // the sample is taken inside the diagnostic rather than by every caller.
  static void noteRenderStart();

  // onDemandGlyphs: glyphs this render had to read one at a time because the prewarm did not
  // cover them. A prewarm naming the wrong font reports success and shows up only here.
  // miniRebuilds/miniRebuildMs: times this render found the resident glyph arena insufficient and
  // rebuilt it, and how long that took. Zero on-demand glyphs with a rebuild count climbing per
  // render is a caller warming one string at a time, which no other figure here distinguishes from
  // drawing that is simply slow.
  static void noteRender(const char* activityName, unsigned long durationMs, uint32_t onDemandGlyphs,
                         uint32_t miniRebuilds, uint32_t miniRebuildMs);

  // The band the last list screen handed FreeInkUI, the row pitch it drew at, and the row count
  // that fits by that arithmetic. A row laid out below the glass is still selectable, so the
  // cursor can walk off the visible area and the viewport will not follow it -- comparing this
  // count against the rows actually on screen says whether the band is taller than the panel.
  static void noteListBand(int bandY, int bandHeight, int rowHeight, int visibleRows, int screenHeight);

  // Bracket the frame's glyph prewarm. Reports the heap it consumed, which separates "the glyph
  // caches took the memory" from "the render took it somewhere else": a file browser page turn was
  // seen to consume 46 KB and never give it back, with nothing to say what took it.
  static void noteUiPrewarmBegin();
  static void noteUiPrewarmEnd();

  // Heap checkpoints across one book-open sequence, to break the fixed ~85KB reader footprint
  // into its stages (epub metadata, reader font load, section load/build, first page). Slots are
  // write-once until the next noteOpenBegin(), so renderBook re-runs don't overwrite the first
  // open's figures. Reported as open_heap= in the diag file.
  static void noteOpenBegin();
  static void noteOpenStage(uint8_t slot, const char* label);

  // Heap around the reader's teardown: free before the section/epub release, free
  // and largest block after. Together with open_heap's "enter" this answers "how
  // much of the open cost came back when the book was closed" -- the question the
  // 30KB-at-enter crash session left open. Reported as close_heap= in the diag file.
  static void noteCloseHeap(uint32_t beforeFreeKb, uint32_t afterFreeKb, uint32_t afterMaxKb);

  // What the page scope's scan pass handed to the prewarm (bytes recorded, distinct fonts) and the
  // running count of prewarm() entry bails (scratch alloc failure / zero heap budget). Splits the
  // "prewarm reported done in 10ms yet the draw faulted a screenful" symptom into its three
  // possible causes; see the field comments in InputDiag.cpp.
  static void noteScanOutcome(uint32_t scanBytes, uint8_t scanFonts, uint32_t prewarmEntryFails,
                              uint32_t scanFontOverflows);

  // One page render's phase breakdown, in milliseconds. renderContents already measures these for
  // LOG_DBG; on a device with no serial console that measurement had nowhere to go, which is why the
  // three seconds a page turn costs stayed unattributed through two wrong guesses.
  static void notePageRender(unsigned long prewarmMs, unsigned long drawMs, unsigned long displayMs);

  // The draw phase split one level further: laying the page's blocks down, and the status bar.
  // Needed because the body-cell loops inside renderVertical accounted for 38 ms of a 520 ms draw --
  // the rest is somewhere neither of them covers.
  static void notePageDrawParts(unsigned long blocksMs, unsigned long statusBarMs);

  // Where renderVertical's time went for one page. Vertical drawing measured 2119 ms against
  // horizontal's 76 ms on identical text; this splits that figure into the body cells, the pass that
  // measures each ruby run, and the pass that draws it.
  static void noteVerticalRender(unsigned long bodyMs, unsigned long bodyCells, unsigned long rubyMeasureMs,
                                 unsigned long rubyDrawMs, unsigned long rubyGroups);

  // The two antialiasing planes side by side, kept for the worst LSB seen. They run identical loops
  // over identical content, yet the first has measured 2192 ms against the second's 72 ms -- so the
  // first pass is warming something the second then reuses. These name the two candidates: glyphs
  // fetched from the card one at a time, and .pxc draws that missed the RAM slot. Whichever column
  // carries the gap decides what to fix; guessing at this cost eight wrong theories once already.
  static void noteGrayscaleSplit(unsigned long lsbMs, unsigned long lsbGlyphs, unsigned long lsbSdMs,
                                 unsigned long lsbSdDraws, unsigned long msbMs, unsigned long msbGlyphs,
                                 unsigned long msbSdMs, unsigned long msbSdDraws);

  // One Section::buildSomeMore() call: the spine item, the page-count watermark before and
  // after, and how long it took. buildSomeMore has no internal time budget -- it lays out
  // whatever chunk it's given as one atomic call, holding RenderLock (and, from most call
  // sites, HalPowerManager::Lock) for the duration -- so a single pathological page anywhere
  // in a chapter can freeze input for as long as that one call takes. render_max_ms alone
  // can't say *where*: this pins the worst chunk to a spine index and page range so a repeat
  // capture can point at the actual content instead of just the duration.
  static void noteBuildChunk(int spineIndex, uint16_t pageCountBefore, uint16_t pageCountAfter,
                             unsigned long durationMs);

  // Sum of every buildSomeMore() call made to catch one render's target page up, across
  // however many chunks that took. A render can be slow from many cheap chunks in a long
  // loop just as easily as from one expensive one; noteBuildChunk's per-chunk max misses
  // that shape entirely, so this pins the worst render-level total separately.
  static void noteBuildTotal(int spineIndex, unsigned long totalMs, int chunkCount);

  // Headroom a layout pass had when it started: free heap, largest block, and the token count
  // it was about to size its arrays by. The smallest of these across a session says how close
  // ordinary chapters run to the point where the pass has to give up (a 2026-09-10 crash had
  // it at ~1 KB, laying out 648 tokens).
  static void noteBuildHeadroom(uint32_t freeHeap, uint32_t maxAlloc, uint32_t words);

  // The .cpfont the reader is pointed at, taken at load: its name, how many styles it carries,
  // the em size and glyph count of the first, and the bytes it holds permanently (coverage
  // intervals, kern classes, ligature pairs) before any page is drawn. A report from a device
  // that "got slow after changing the font" is unreadable without this line.
  // flash/flashBytes: whether the reads go to the copy in the inactive OTA slot and how many
  // leading bytes of the file it holds; scaleNum/scaleDen: the glyph scale applied at load (an
  // 18 pt drawn from the 16 pt file reads 18/16 here and is otherwise indistinguishable from the
  // real 18 pt file in every other line of this report).
  static void noteFontChoice(const char* path, uint8_t styles, uint8_t advanceY, uint32_t glyphs,
                             uint32_t residentBytes, bool flash, uint32_t flashBytes, uint8_t scaleNum,
                             uint8_t scaleDen);

  // The SPI clock the SD card was actually opened at. The X3 routes its card through the GPIO
  // matrix, which is rated lower than the SDK's 40 MHz default, so a throughput figure means
  // nothing without knowing which rate produced it.
  static void noteSdClock(uint32_t hz);

  // The font copy in flash: what the boot check and each copy attempt decided. One preformatted
  // line per event, newest last, three kept. A page that still reads the card with the copy
  // switched on is unreadable without knowing which of "no candidate", "copy invalid" or
  // "copy failed" it was.
  static void noteFontCopy(const char* line);
  // A CSS-sized variant of the reader font: loaded, or skipped so the text keeps the reader size.
  static void noteFontVariant(uint8_t pointSize, bool loaded, uint32_t maxAlloc);

  // The geometry a vertical page was actually laid out with: the full-width cell, the column
  // pitch (cell + gap), the ruby reserve at the right edge, the viewport, and how many columns
  // that works out to. Without these the column count on the device cannot be reconciled with
  // the font size and the margin/line-spacing settings -- which is exactly what a report of
  // "the page holds fewer columns now" needs (2026-09-11).
  static void noteVerticalLayout(uint16_t cell, uint16_t pitch, uint16_t rubyReserve, uint16_t viewportWidth,
                                 uint16_t viewportHeight);

  // A layout pass that refused to lay out a paragraph, line or column. Refusing is not a crash --
  // it abandons the chapter build and the reader shows "Failed to index" -- so the report has to
  // name which of the six checks refused and on how many tokens, or the failure is unattributable.
  // kind: 1 vertical paragraph gate, 2 vertical token heights, 3 vertical column probe,
  //       4 vertical column TextBlock, 5 horizontal paragraph gate, 6 horizontal line probe.
  static void noteLayoutGiveUp(uint8_t kind, uint32_t tokens);

  // Time the render spent waiting for the panel to finish the black-and-white refresh before the
  // grayscale planes can be pushed. Reported on its own because it used to be counted as part of
  // the first grayscale plane, where it read as a drawing cost and was chased twice as one.
  static void noteRefreshWait(unsigned long ms);

  // The two grayscale plane loops, each split into composing the strip in RAM and pushing it to
  // the panel. They do identical work, so a large difference between them is not drawing: it is
  // the bus waiting on a panel that has not finished the black-and-white refresh.
  static void noteGrayscalePhases(unsigned long lsbDrawMs, unsigned long lsbPushMs, unsigned long msbDrawMs,
                                  unsigned long msbPushMs);

  // One laid-out page written to the card during a section build. Counted and summed so the
  // storage-bound part of a build is separable from the parse/measure part before anything is
  // attributed to "the build being slow".
  static void noteBuildPageWrite(unsigned long ms);

  // Advance-table work a build did, sampled when the build finishes: SD fetch calls and their
  // total time, how full the table got against its cap, and how many fetches were refused
  // because it was already full. Past the cap every measurement of an uncached codepoint costs
  // a per-glyph load, so a non-zero full_skips changes what the rest of the build is doing.
  static void noteBuildFontWork(uint32_t calls, uint32_t ms, uint32_t tableMax, uint32_t tableLimit,
                                uint32_t fullSkips);
  // Widths measured past the full table without loading bitmaps (SdCardFont::readAdvanceOnly):
  // calls, how many went to the card, and the time those card reads took. Cumulative.
  static void noteBuildAdvanceOnly(uint32_t calls, uint32_t sdReads, uint32_t ms);

  // One page-glyph prewarm: how many glyphs the heap allowed and how many the page asked for.
  // When the two meet, the budget bit and the rest of the page faults in one glyph at a time --
  // the number that moves when the glyphs get bigger rather than the markup more complex.
  static void notePrewarmBudget(uint32_t budgetGlyphs, uint32_t wantedGlyphs, uint32_t freeHeap);

  // Codepoints the render had to fetch one at a time because the prewarmed arena did not hold
  // them. The last few are printed: which characters they are says whether the prewarm missed a
  // font (they will share one script or style), a whole page (the arena was evicted), or just
  // the tail of a dense one.
  static void noteGlyphMiss(uint32_t codepoint, uint8_t style);

  // Idle next-chapter build: one startBuild, and one buildSomeMore() tick with the pages it
  // produced. Reported with the CPU clock the slowest tick ran at, since a tick that lands
  // after the idle downclock would run at a fraction of the speed and look like a bad page.
  static void noteLookaheadStart();
  static void noteLookaheadChunk(int spineIndex, uint16_t pagesBuilt, unsigned long durationMs, bool completed);
  static void noteLookaheadRelease();
  // Grayscale pass cut short because a press was latched during the render.
  static void noteAaAborted();

  // One UI glyph prewarm that reported failure (see UiGlyphPrewarm). Records the count and the
  // tightest max-alloc seen at such a failure, so a slow list screen can be attributed to the
  // prewarm not landing rather than to the drawing itself.
  static void noteUiPrewarmFailure();

  // One chapter-image processing event (found/probe/extract/alt/lazy-extract), with the heap at
  // that moment. Rewrites /image-diag.txt per event, same crash-surviving scheme as noteOpenStage:
  // image failures happen mid-build under RenderLock where the periodic flush never runs. The
  // ring keeps the last 24 events, enough for every image in the diagnostic EPUB.
  static void noteImageEvent(const char* line);
  // A named point for heap_min_log only: marks where a render or build has got to, so a
  // fall of the heap low-water mark can be placed between two of them.
  static void notePoint(const char* tag);
  // Writes every heap block (used ones of 256 B and more with their first 24 bytes, free
  // ones of 1 KB and more) to /heap-map-boot.txt the first time in a boot and to
  // /heap-map.txt after that, so the Home heap after reading can be set beside the Home
  // heap before any book. A label starting with "web" goes to /heap-map-web.txt instead. The
  // first word of a C++ object is its vtable, which the ELF's symbol table names; string data
  // reads as text.
  static void dumpHeapMap(const char* label);
  // Heap owners into /heap-low.txt whenever the heap is lower than at the last call (by 512 B),
  // regardless of the 16 KB threshold. For transient lows inside one call, such as a web request.
  static void snapshotHeapOwnersIfLower(const char* in, const char* after);

  // Snapshot the RTC log ring. A failure capture displaces a pending informational one: the
  // periodic flush is seconds away, and a slow render taken just before a build failed used to
  // keep the failure's own log ring from ever reaching the card (2026-09-11).
  static void captureLogs(const char* reason, bool failure = false);

  // Write the report and any pending capture now, ignoring the usual interval. For failure paths,
  // where the session may not survive to the next scheduled flush.
  static void flushNow();

  // Rewrites the snapshot on the SD card, at most every few seconds.
  static void flush(bool inputActive);
};
#else
class InputDiag {
 public:
  static void sample(unsigned long, bool, bool) {}
  static void noteRenderStart() {}
  static void noteRender(const char*, unsigned long, uint32_t, uint32_t, uint32_t) {}
  static void noteListBand(int, int, int, int, int) {}
  static void noteUiPrewarmBegin() {}
  static void noteUiPrewarmEnd() {}
  static void noteOpenBegin() {}
  static void noteOpenStage(uint8_t, const char*) {}
  static void noteCloseHeap(uint32_t, uint32_t, uint32_t) {}
  static void noteScanOutcome(uint32_t, uint8_t, uint32_t, uint32_t) {}
  static void notePageRender(unsigned long, unsigned long, unsigned long) {}
  static void notePageDrawParts(unsigned long, unsigned long) {}
  static void noteVerticalRender(unsigned long, unsigned long, unsigned long, unsigned long, unsigned long) {}
  static void noteGrayscaleSplit(unsigned long, unsigned long, unsigned long, unsigned long, unsigned long,
                                 unsigned long, unsigned long, unsigned long) {}
  static void noteBuildChunk(int, uint16_t, uint16_t, unsigned long) {}
  static void noteBuildTotal(int, unsigned long, int) {}
  static void noteBuildHeadroom(uint32_t, uint32_t, uint32_t) {}
  static void noteGlyphMiss(uint32_t, uint8_t) {}
  static void noteFontChoice(const char*, uint8_t, uint8_t, uint32_t, uint32_t, bool, uint32_t, uint8_t, uint8_t) {}
  static void notePrewarmBudget(uint32_t, uint32_t, uint32_t) {}
  static void noteSdClock(uint32_t) {}
  static void noteFontVariant(uint8_t, bool, uint32_t) {}
  static void noteFontCopy(const char*) {}
  static void noteVerticalLayout(uint16_t, uint16_t, uint16_t, uint16_t, uint16_t) {}
  static void noteLayoutGiveUp(uint8_t, uint32_t) {}
  static void noteRefreshWait(unsigned long) {}
  static void noteGrayscalePhases(unsigned long, unsigned long, unsigned long, unsigned long) {}
  static void noteBuildPageWrite(unsigned long) {}
  static void noteBuildFontWork(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
  static void noteBuildAdvanceOnly(uint32_t, uint32_t, uint32_t) {}
  static void noteLookaheadStart() {}
  static void noteLookaheadChunk(int, uint16_t, unsigned long, bool) {}
  static void noteLookaheadRelease() {}
  static void noteAaAborted() {}
  static void noteUiPrewarmFailure() {}
  static void noteImageEvent(const char*) {}
  static void notePoint(const char*) {}
  static void dumpHeapMap(const char*) {}
  static void snapshotHeapOwnersIfLower(const char*, const char*) {}
  static void captureLogs(const char*, bool = false) {}
  static void flushNow() {}
  static void flush(bool) {}
};
#endif
