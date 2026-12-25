#include "TextBlock.h"

#include <BidiUtils.h>
#include <EpdFontData.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryManager.h>
#include <Serialization.h>
#include <Utf8.h>
#include <VerticalTextUtils.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <string_view>

#include "../InlineImageToken.h"
#include "ImageBlock.h"
#ifdef INPUT_DIAG
#include <Arduino.h>
#endif

#include "../../../../src/fontIds.h"
#include "../CjkBreaks.h"

size_t TextBlock::arenaSize(const uint16_t wordCount, const bool hasFocus, const bool hasVertical,
                            const uint16_t textBytes, const bool hasDisplay, const uint16_t displayBytes) {
  // Layout documented in TextBlock.h: 16-bit arrays first, then 8-bit arrays, then text.
  size_t size =
      static_cast<size_t>(wordCount) * (sizeof(SourceRange) + sizeof(uint16_t) + sizeof(int16_t) + sizeof(uint8_t));
  if (hasVertical) {
    size += static_cast<size_t>(wordCount) * sizeof(int16_t);
  }
  if (hasFocus) {
    size += static_cast<size_t>(wordCount) * (sizeof(uint16_t) + sizeof(uint8_t));
  }
  if (hasDisplay) {
    size += static_cast<size_t>(wordCount) * sizeof(uint16_t) + displayBytes;
  }
  return size + textBytes;
}

void TextBlock::bindArenaPointers() {
  uint8_t* base = arena.get();
  const size_t wc = numWords;
  sourceRanges = reinterpret_cast<const SourceRange*>(base);
  base += wc * sizeof(SourceRange);
  textOffArr = reinterpret_cast<const uint16_t*>(base);
  xposArr = reinterpret_cast<const int16_t*>(base + wc * 2);
  size_t off = wc * 4;
  // ypos stays among the 16-bit arrays (right after xpos) so 2-byte alignment holds.
  if (isVertical) {
    yposArr = reinterpret_cast<const int16_t*>(base + off);
    off += wc * 2;
  }
  if (focusPresent) {
    focusSplitXArr = reinterpret_cast<const uint16_t*>(base + off);
    off += wc * 2;
  }
  if (displayPresent) {
    off += wc * 2;
  }
  stylesArr = base + off;
  off += wc;
  if (focusPresent) {
    focusBoundaryArr = base + off;
    off += wc;
  }
  textArr = reinterpret_cast<const char*>(base + off);
}

TextBlock::TextBlock(const std::vector<std::string>& words, const std::vector<int16_t>& wordXpos,
                     const std::vector<EpdFontFamily::Style>& wordStyles, const std::vector<uint8_t>& focusBoundary,
                     const std::vector<uint16_t>& focusSplitX, const BlockStyle& blockStyle,
                     std::vector<std::string> rubyTexts, std::vector<LinkSpan> linkSpans,
                     const std::vector<SourceRange>& ranges, const uint16_t paragraphStartWord,
                     const std::vector<std::string>& displayWords)
    : blockStyle(blockStyle),
      paragraphStartWord(paragraphStartWord),
      rubyTexts(std::move(rubyTexts)),
      linkSpans(std::move(linkSpans)) {
  // Same invariant as deserialize(): a block never holds an all-empty rubyTexts, so a
  // ruby-less line costs nothing beyond its arena. The layout engine hands one over for
  // every line it extracts, ruby or not; release it here rather than carrying it for the
  // block's lifetime. Move-assigning an empty vector frees the buffer (clear() would not).
  if (!hasRuby()) {
    this->rubyTexts = std::vector<std::string>{};
  }

  // Focus annotations are optional: empty vectors mean no word in this block has a split.
  // When present, they must be sized in lockstep with words[].
  const bool hasFocus = !focusBoundary.empty();
  const bool hasDisplay = !displayWords.empty();
  if ((!ranges.empty() && ranges.size() != words.size()) || words.size() != wordXpos.size() ||
      words.size() != wordStyles.size() || words.size() > 10000 ||
      (paragraphStartWord != UINT16_MAX && paragraphStartWord >= words.size()) ||
      (hasFocus && (words.size() != focusBoundary.size() || words.size() != focusSplitX.size())) ||
      (hasDisplay && words.size() != displayWords.size())) {
    LOG_ERR("TXB", "Construction failed: size mismatch (words=%u, xpos=%u, styles=%u, boundary=%u, splitX=%u)",
            static_cast<uint32_t>(words.size()), static_cast<uint32_t>(wordXpos.size()),
            static_cast<uint32_t>(wordStyles.size()), static_cast<uint32_t>(focusBoundary.size()),
            static_cast<uint32_t>(focusSplitX.size()));
    isValid = false;
    return;
  }

  numWords = static_cast<uint16_t>(words.size());
  focusPresent = hasFocus;
  displayPresent = hasDisplay;
  if (numWords == 0) {
    displayPresent = false;
    return;  // valid empty block, no arena
  }

  // Pass 1: total text size, one NUL per word. A line is at most a physical
  // row of the page, so uint16_t offsets are ample; reject anything larger.
  size_t totalText = 0;
  for (const auto& w : words) totalText += w.size() + 1;
  if (totalText > UINT16_MAX) {
    LOG_ERR("TXB", "Construction failed: text size %u exceeds arena limit", static_cast<uint32_t>(totalText));
    numWords = 0;
    focusPresent = false;
    isValid = false;
    return;
  }
  textBytes = static_cast<uint16_t>(totalText);
  size_t totalDisplay = 0;
  if (displayPresent) {
    for (const auto& d : displayWords) totalDisplay += d.empty() ? 0 : d.size() + 1;
    if (totalDisplay > UINT16_MAX - 1) {
      LOG_ERR("TXB", "Display text %u bytes exceeds arena limit; drawing unshaped",
              static_cast<uint32_t>(totalDisplay));
      displayPresent = false;
      totalDisplay = 0;
    }
    // Every word draws as its own text (nothing was shaped or reordered).
    if (totalDisplay == 0) displayPresent = false;
  }
  displayBytes = static_cast<uint16_t>(totalDisplay);

  const size_t size = arenaSize(numWords, focusPresent, /*hasVertical=*/false, textBytes, displayPresent, displayBytes);
  arena = makeUniqueNoThrow<uint8_t[]>(size);
  if (!arena) {
    // Evict rebuildable caches (SD-font mini data, render glyph cache) and
    // retry once before declaring the line lost.
    freeink::MemoryManager::instance().ensureFree(size + 4 * 1024);
    arena = makeUniqueNoThrow<uint8_t[]>(size);
  }
  if (!arena) {
    LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
    numWords = 0;
    textBytes = 0;
    displayBytes = 0;
    focusPresent = false;
    displayPresent = false;
    isValid = false;
    return;
  }
  bindArenaPointers();

  // Pass 2: fill. Mutable aliases of the const views bound above.
  auto* textOff = const_cast<uint16_t*>(textOffArr);
  auto* xpos = const_cast<int16_t*>(xposArr);
  auto* styles = const_cast<uint8_t*>(stylesArr);
  auto* text = const_cast<char*>(textArr);
  uint16_t off = 0;
  for (uint16_t i = 0; i < numWords; i++) {
    const_cast<SourceRange*>(sourceRanges)[i] = ranges.empty() ? SourceRange{} : ranges[i];
    textOff[i] = off;
    xpos[i] = wordXpos[i];
    styles[i] = static_cast<uint8_t>(wordStyles[i]);
    memcpy(text + off, words[i].data(), words[i].size());
    off += static_cast<uint16_t>(words[i].size());
    text[off++] = '\0';
  }
  if (focusPresent) {
    auto* splitX = const_cast<uint16_t*>(focusSplitXArr);
    auto* boundary = const_cast<uint8_t*>(focusBoundaryArr);
    for (uint16_t i = 0; i < numWords; i++) {
      splitX[i] = focusSplitX[i];
      boundary[i] = focusBoundary[i];
    }
  }
  if (displayPresent) {
    auto* displayOff = const_cast<uint16_t*>(displayOffsets());
    auto* display = const_cast<char*>(displayText());
    uint16_t dOff = 0;
    for (uint16_t i = 0; i < numWords; i++) {
      if (displayWords[i].empty()) {
        displayOff[i] = NO_DISPLAY;
        continue;
      }
      displayOff[i] = dOff;
      memcpy(display + dOff, displayWords[i].data(), displayWords[i].size());
      dOff += static_cast<uint16_t>(displayWords[i].size());
      display[dOff++] = '\0';
    }
  }
}

TextBlock::TextBlock(VerticalTag, const std::vector<std::string>& words, const std::vector<int16_t>& wordXpos,
                     const std::vector<int16_t>& wordYpos, const std::vector<EpdFontFamily::Style>& wordStyles,
                     const BlockStyle& blockStyle, std::vector<std::string> rubyTexts, const uint16_t cellWidth,
                     std::vector<LinkSpan> linkSpans)
    : blockStyle(blockStyle),
      vertCellWidth(cellWidth),
      rubyTexts(std::move(rubyTexts)),
      linkSpans(std::move(linkSpans)) {
  // Same invariant the horizontal constructor keeps: never hold an all-empty rubyTexts.
  // A column split out of a ruby-bearing paragraph often lands entirely on unannotated
  // words, and that column should not pay for a vector of empty strings.
  if (!hasRuby()) {
    this->rubyTexts = std::vector<std::string>{};
  }

  if (words.size() != wordXpos.size() || words.size() != wordYpos.size() || words.size() != wordStyles.size() ||
      words.size() > 10000) {
    LOG_ERR("TXB", "Vertical construction failed: size mismatch (words=%u, xpos=%u, ypos=%u, styles=%u)",
            static_cast<uint32_t>(words.size()), static_cast<uint32_t>(wordXpos.size()),
            static_cast<uint32_t>(wordYpos.size()), static_cast<uint32_t>(wordStyles.size()));
    isValid = false;
    return;
  }

  numWords = static_cast<uint16_t>(words.size());
  isVertical = true;
  focusPresent = false;
  if (numWords == 0) {
    return;  // valid empty block, no arena
  }

  size_t totalText = 0;
  for (const auto& w : words) totalText += w.size() + 1;
  if (totalText > UINT16_MAX) {
    LOG_ERR("TXB", "Vertical construction failed: text size %u exceeds arena limit", static_cast<uint32_t>(totalText));
    numWords = 0;
    isVertical = false;
    isValid = false;
    return;
  }
  textBytes = static_cast<uint16_t>(totalText);

  const size_t size = arenaSize(numWords, focusPresent, isVertical, textBytes, /*hasDisplay=*/false, 0);
  arena = makeUniqueNoThrow<uint8_t[]>(size);
  if (!arena) {
    // Same one retry as the horizontal constructor.
    freeink::MemoryManager::instance().ensureFree(size + 4 * 1024);
    arena = makeUniqueNoThrow<uint8_t[]>(size);
  }
  if (!arena) {
    LOG_ERR("TXB", "OOM: vertical arena %u bytes", static_cast<uint32_t>(size));
    numWords = 0;
    textBytes = 0;
    isVertical = false;
    isValid = false;
    return;
  }
  bindArenaPointers();

  auto* textOff = const_cast<uint16_t*>(textOffArr);
  auto* xpos = const_cast<int16_t*>(xposArr);
  auto* ypos = const_cast<int16_t*>(yposArr);
  auto* styles = const_cast<uint8_t*>(stylesArr);
  auto* text = const_cast<char*>(textArr);
  uint16_t off = 0;
  for (uint16_t i = 0; i < numWords; i++) {
    const_cast<SourceRange*>(sourceRanges)[i] = SourceRange{};
    textOff[i] = off;
    xpos[i] = wordXpos[i];
    ypos[i] = wordYpos[i];
    styles[i] = static_cast<uint8_t>(wordStyles[i]);
    memcpy(text + off, words[i].data(), words[i].size());
    off += static_cast<uint16_t>(words[i].size());
    text[off++] = '\0';
  }
}

namespace {
// Re-derive the token's vertical behaviour at draw time. layoutVerticalColumns
// classified it the same way from the same text, so this stays in step without
// widening the cached block format with a per-word behaviour array.
//
// Upright: CJK, kana and the punctuation table. Tate-chu-yoko: runs of 1-2 digits and
// an exclamation/question pair, set upright inside one cell. Everything else (Latin
// words, 3+ digit numbers) is sideways.
bool isTateChuYokoToken(const char* word) {
  if (VerticalTextUtils::isTateChuYokoPunctuationPair(word)) return true;
  if (word[0] < '0' || word[0] > '9') return false;
  int digits = 0;
  for (const char* p = word; *p != '\0'; ++p) {
    if (*p < '0' || *p > '9') return false;
    digits++;
  }
  return digits <= 2;
}

bool isSidewaysToken(const char* word) {
  const auto* p = reinterpret_cast<const unsigned char*>(word);
  const uint32_t first = utf8NextCodepoint(&p);
  if (first == 0) return false;
  if (VerticalTextUtils::isUprightInVertical(first) ||
      VerticalTextUtils::getVerticalPunctuationOffset(first) != nullptr) {
    return false;
  }
  return !isTateChuYokoToken(word);
}

// Ruby written in Latin script is turned clockwise and run down the column, the same way
// a Latin word in the body is. Stacking it a letter at a time upright is what a reader
// sees as a smear rather than a word: the stack advances by each letter's own width, and
// a proportional 'i' or 'r' is a fraction as wide as it is tall, so the letters print on
// top of each other. Anything with a CJK character in it keeps the upright stack, where
// mixing the two would be worse than either.
//
// A reading that is only digits turns with the rest, where the body would set one or two
// of them upright as tate-chu-yoko. That divergence is deliberate, not an oversight: ruby
// is already half size, so a two-digit reading set upright across the column would leave
// each digit a quarter of the body's width -- consistent with the body, and unreadable.
// Checked on the device against the chapter of test/epubs-ja that carries 3, 12 and 2024
// as readings for exactly this comparison.
bool isSidewaysRuby(const char* ruby) {
  const auto* p = reinterpret_cast<const unsigned char*>(ruby);
  bool sawGlyph = false;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&p)) != 0) {
    if (VerticalTextUtils::isUprightInVertical(cp) || VerticalTextUtils::getVerticalPunctuationOffset(cp) != nullptr) {
      return false;
    }
    sawGlyph = true;
  }
  return sawGlyph;
}

// How far a reading runs down the column. It depends on the reading alone and not on what
// it annotates, which is what lets the column's total be counted in one cheap walk before
// any of it is placed.
//
// The upright stack advances on a fixed half-em, not on each glyph's own width. For kana
// and kanji the two are the same number, since a full-width glyph halved by SUP is exactly
// the half cell; for anything proportional they are not, and the glyph width is the wrong
// one -- it measures across the line, and the stack runs down it. JIS X 4051 sets ruby on
// that fixed pitch for the same reason. Turned, a run's extent down the column is instead
// its width across the line, which is what getTextAdvanceX reports.
int rubyRunSpan(const GfxRenderer& renderer, const int fontId, const char* ruby, const int rubyCellWidth) {
  if (isSidewaysRuby(ruby)) {
    return renderer.getTextAdvanceX(fontId, ruby, EpdFontFamily::SUP);
  }
  int cells = 0;
  const auto* cp = reinterpret_cast<const unsigned char*>(ruby);
  while (utf8NextCodepoint(&cp) != 0) cells++;
  return cells * rubyCellWidth;
}

// Separation kept between the ruby of one group and the next down the column. One pixel
// is the least that reads as two runs rather than one on a 1-bit panel; more than that
// costs column space, which the ruby that needs separating is already short of.
constexpr int RUBY_GROUP_GAP = 1;

// Baseline of an upright glyph below the top of its cell. Japanese faces draw kanji in an em box
// that reaches 0.88 em above the baseline. Their line metrics cannot place it: they differ by
// face (NotoSansJP: 1.16 em above, 0.29 below).
constexpr int uprightBaseline(const int cellWidth) { return (cellWidth * 88 + 50) / 100; }
}  // namespace

#ifdef INPUT_DIAG
namespace {
// Accumulated across the blocks of one page; drained by takeVerticalRenderStats().
uint32_t vBodyMs = 0;
uint32_t vBodyCells = 0;
uint32_t vRubyMeasureMs = 0;
uint32_t vRubyDrawMs = 0;
uint32_t vRubyGroups = 0;
}  // namespace

TextBlock::VerticalRenderStats TextBlock::takeVerticalRenderStats() {
  const VerticalRenderStats stats{vBodyMs, vBodyCells, vRubyMeasureMs, vRubyDrawMs, vRubyGroups};
  vBodyMs = 0;
  vBodyCells = 0;
  vRubyMeasureMs = 0;
  vRubyDrawMs = 0;
  vRubyGroups = 0;
  return stats;
}
#endif

int TextBlock::verticalCellWidth(const GfxRenderer& renderer, const int fontId) const {
  // The layout's cell width travels with the block; the scan below only serves
  // blocks serialized before it did, and misses on columns holding no upright word.
  int cellWidth = vertCellWidth;
  for (uint16_t i = 0; i < numWords && cellWidth == 0; i++) {
    if (InlineImageToken::is(wordText(i))) continue;
    if ((wordStyle(i) & EpdFontFamily::VERTICAL_FLIP) == 0 && !isSidewaysToken(wordText(i))) {
      cellWidth = renderer.getTextAdvanceX(fontId, wordText(i), drawStyle(i));
    }
  }
  if (cellWidth == 0) {
    // Not the line height: that is the source font's own hhea metric and differs by nearly half
    // between faces at the same point size, which would draw this block's cells at a different
    // width from the one the parser laid the columns out with (see getCjkCellWidth).
    cellWidth = renderer.getCjkCellWidth(fontId);
  }
  return cellWidth;
}

TextBlock::VerticalFace TextBlock::verticalFace(const GfxRenderer& renderer, const int sectionFontId,
                                                const uint16_t i) const {
  const int blockFont = renderFontId(renderer, blockFontId(sectionFontId), sectionFontId);
  const int font = wordFontData ? renderFontId(renderer, wordFontId(i, sectionFontId), sectionFontId) : blockFont;
  return {font, font == blockFont ? verticalCellWidth(renderer, blockFont) : renderer.getCjkCellWidth(font)};
}

int TextBlock::verticalExtent(const GfxRenderer& renderer, const uint16_t i, const VerticalFace& face) const {
  if (i + 1 < numWords && yposArr[i + 1] > yposArr[i]) return yposArr[i + 1] - yposArr[i];
  // The column's last word has nothing below it to measure against.
  return stackedAdvance(renderer, i, face);
}

int TextBlock::stackedAdvance(const GfxRenderer& renderer, const uint16_t i, const VerticalFace& face) const {
  const int fontId = face.fontId;
  const int cellWidth = face.cellWidth;
  // layoutVerticalColumns' rule, re-derived from the token as renderVertical does: an image's
  // height; one cell for tate-chu-yoko and U+3000; half a cell for a lone squeezed mark; else
  // the glyph advance -- a sideways run ("i", "「abc" from text-orientation: sideways) and an
  // upright character alike. Tate-chu-yoko is a natural one (1-2 digits, !?) without the flag,
  // or a run that would turn by nature but carries it (text-combine-upright, upright Latin).
  // Character spacing is added after, as the layout does, so this matches the ypos step.
  const auto base = [&]() {
    const char* word = wordText(i);
    const int img = InlineImageToken::advance(word);
    if (img > 0) return img;
    const auto* p = reinterpret_cast<const unsigned char*>(word);
    const uint32_t cp = utf8NextCodepoint(&p);
    const bool loneCodepoint = *p == '\0';
    if ((wordStyle(i) & EpdFontFamily::VERTICAL_FLIP) != 0) {
      if (isSidewaysToken(word)) return cellWidth;
    } else {
      if (isTateChuYokoToken(word) || cp == 0x3000) return cellWidth;
      if (loneCodepoint && VerticalTextUtils::verticalHalfWidthKind(cp) != VerticalTextUtils::HalfWidthKind::None) {
        return cellWidth / 2;
      }
    }
    return renderer.getTextAdvanceX(fontId, word, drawStyle(i));
  };
  return std::max(1, base() + blockStyle.characterSpacing);
}

void TextBlock::renderVertical(const GfxRenderer& renderer, const int sectionFontId, const int x, const int y) const {
  // Each token is stacked at its precomputed (xpos, ypos): CJK and kana upright,
  // Latin runs and the rotating punctuation turned clockwise (see VERTICAL_PUNCTUATION).
  //
  // Both adjustments below are measured against the full-width character cell -- the
  // em advance layoutVerticalColumns stacked by -- and NOT the column pitch. The two
  // differ: the pitch is the font's line height, which for a CJK face runs well wider
  // than the em (NotoSansJP 16pt: 48 px pitch, 33 px em). Upright glyphs land against
  // the cell's left edge, so centring anything on the pitch instead pushes it right,
  // out of line with the column of kanji above and below it.
  //
  // Every upright token is full-width, so the first one measures the cell for the whole
  // block. A block of nothing but Latin has none to measure; fall back to the line height,
  // matching layoutVerticalColumns' own fallback for cjkCharAdvance.
  //
  // Words in another size bring their own font and cell; selectFace switches to word i's. The
  // layout centred each cell on the column through xpos.
  int fontId = 0;
  int cellWidth = 0;

  // Cell top -> the y drawText expects: drawText adds the ascender itself.
  int ascender = 0;
  int uprightYAdjust = 0;
  const auto selectFace = [&](const uint16_t i) {
    if (fontId != 0 && !wordFontData) return;  // one font for the whole column
    const VerticalFace face = verticalFace(renderer, sectionFontId, i);
    if (face.fontId == fontId) return;
    fontId = face.fontId;
    cellWidth = face.cellWidth;
    ascender = renderer.getFontAscenderSize(fontId);
    uprightYAdjust = uprightBaseline(cellWidth) - ascender;
  };
  if (numWords > 0) selectFace(0);

  // Extent of word i down the column, as the layout stacked it (and the selection measures it).
  const auto wordAdvance = [&](const uint16_t i) {
    return stackedAdvance(renderer, i,
                          wordFontData ? verticalFace(renderer, sectionFontId, i) : VerticalFace{fontId, cellWidth});
  };

  // A vertical block is one column, so its own stacking positions give the column's
  // extent: ruby is clamped to it below.
  int columnTop = 0;
  int columnEnd = 0;
  if (blockHasRubyExtent()) {
    columnTop = yposArr[0] + y;
    const uint16_t lastWord = numWords - 1;
    columnEnd = yposArr[lastWord] + y + wordAdvance(lastWord);
  }

  // Ruby sits to the right of the words it annotates, the vertical counterpart of
  // sitting above them. The grouping is the horizontal path's, unchanged: the leader
  // word carries the text and each continuation word is flagged RUBY_CONTINUE, so the
  // group is however many flagged tokens follow. Per-codepoint tokenisation makes those
  // groups longer than in horizontal mode, not different in kind.
  const bool blockHasRuby = hasRuby();

  // Decoration lines run along the column here, not across it: a side line beside the
  // characters and a strikethrough down through them. Japanese vertical setting puts the
  // side line to the right of the characters, which is also where ruby goes, so a block
  // carrying ruby takes the left instead of overprinting it: ruby owns the right half-cell,
  // and JLREQ has no rule on the side a bousen takes, so the one that does not collide wins. Accumulated across tokens
  // rather than drawn per token so a decorated run comes out as one line: consecutive cells share an x, and the run
  // ends where the style stops.
  const bool scanning = renderer.isFontCacheScanning();
  struct VerticalDecorationTracker {
    EpdFontFamily::Style style;
    int startY = -1;
    int endY = -1;
    int xPos = 0;

    bool active() const { return startY != -1; }
    void reset() {
      startY = -1;
      endY = -1;
      xPos = 0;
    }
  };

  VerticalDecorationTracker verticalDecorations[] = {
      {EpdFontFamily::UNDERLINE},
      {EpdFontFamily::STRIKETHROUGH},
  };

  // Upright glyphs sit against the cell's left edge and the column pitch is wider than the
  // cell, so the gap the side line wants is just past cellWidth; the strikethrough splits
  // the cell instead.
  const auto verticalDecorationX = [&](const EpdFontFamily::Style style, const int cellX) {
    if ((style & EpdFontFamily::STRIKETHROUGH) != 0) return cellX + cellWidth / 2;
    return blockHasRuby ? cellX - 3 : cellX + cellWidth + 2;
  };
  const auto flushVerticalDecoration = [&](VerticalDecorationTracker& line) {
    if (line.active()) {
      renderer.drawLine(line.xPos, line.startY, line.xPos, line.endY, 2, true);
      line.reset();
    }
  };
  const auto flushVerticalDecorations = [&]() {
    for (auto& line : verticalDecorations) {
      flushVerticalDecoration(line);
    }
  };

#ifdef INPUT_DIAG
  const uint32_t vBodyStart = millis();
  vBodyCells += numWords;
#endif
  for (uint16_t i = 0; i < numWords; i++) {
    const char* word = wordText(i);
    selectFace(i);
    const int cellX = xposArr[i] + x;
    const int cellY = yposArr[i] + y;

    if (InlineImageToken::is(word)) {
      // A character-sized image in the flow: centred on the cell like an upright glyph, drawn
      // through ImageBlock so it comes from the same .pxc cache the page images use (and is
      // skipped during the font-cache scan like they are). The renderer is only const here
      // because the text path never mutates it; the image cache state does.
      flushVerticalDecorations();
      InlineImageToken::Spec spec;
      if (!scanning && InlineImageToken::decode(word, spec)) {
        ImageBlock image(spec.imagePath, spec.srcPath, spec.width, spec.height);
        int drawX = cellX + (cellWidth - spec.width) / 2;
        if (drawX < 0) drawX = 0;
        image.render(const_cast<GfxRenderer&>(renderer), drawX, cellY);
      }
      continue;
    }

    // Which way the token is set. Derived from the text (Latin runs and the rotating
    // punctuation turn, everything else stands), then reversed by the VERTICAL_FLIP bit
    // the parser sets for CSS text-orientation / text-combine-upright.
    const auto* p = reinterpret_cast<const unsigned char*>(word);
    const uint32_t cp = utf8NextCodepoint(&p);
    const VerticalTextUtils::PunctuationOffset* punct = VerticalTextUtils::getVerticalPunctuationOffset(cp);
    const bool flipped = (wordStyle(i) & EpdFontFamily::VERTICAL_FLIP) != 0;
    bool turned = isSidewaysToken(word) || (punct != nullptr && punct->rotate);
    if (flipped) turned = !turned;

    // 約物の二分アキ: layoutVerticalColumns gave this mark half a cell. The ink already sits
    // in one half of the em -- an opening bracket in the far half, a closing one in the near
    // half -- so a closing mark needs nothing and an opening mark is drawn from half a cell
    // back, which lands its ink exactly in the shortened cell. A run that merely opens on one
    // ("「abc" set sideways) and a mark turned by CSS keep their full length.
    const auto halfKind =
        *p == '\0' && !flipped ? VerticalTextUtils::verticalHalfWidthKind(cp) : VerticalTextUtils::HalfWidthKind::None;
    const int halfCell = cellWidth / 2;
    const int halfShift = halfKind == VerticalTextUtils::HalfWidthKind::Opening ? -halfCell : 0;

    // Before the draw branches below, all of which continue: every token contributes the
    // extent the layout stacked it with, whichever way it is set.
    if (!scanning) {
      const EpdFontFamily::Style style = drawStyle(i);
      if (EpdFontFamily::hasTextDecoration(style)) {
        const int extent = wordAdvance(i);
        for (auto& line : verticalDecorations) {
          if ((style & line.style) == 0) {
            flushVerticalDecoration(line);
            continue;
          }
          const int lineX = verticalDecorationX(line.style, cellX);
          if (line.active() && line.xPos != lineX) {
            flushVerticalDecoration(line);
          }
          if (!line.active()) {
            line.startY = cellY;
            line.xPos = lineX;
          }
          line.endY = cellY + extent;
        }
      } else {
        flushVerticalDecorations();
      }
    }

    // Sideways runs: the column reserved the run's *width* as its vertical extent,
    // so drawing it upright would spill across the columns to the left. Brackets and
    // long marks turn the same way: rotating the horizontal glyph also carries its ink
    // to the right corner of the cell on its own, so 「 ends up opening downward at the
    // cell top, 」 closing at the bottom, ー running along the column. The advance is
    // unchanged, so the cell still measures one em.
    if (turned) {
      // centreInk for the punctuation table's marks only: a Latin run keeps the line-box
      // centring that holds successive runs on one axis (see drawTextSideways).
      renderer.drawTextSideways(fontId, cellX, cellY + halfShift, word, cellWidth, true, drawStyle(i),
                                punct != nullptr);
      continue;
    }

    // Punctuation drawn from a horizontal-layout font is in the wrong place for a
    // vertical column (see VERTICAL_PUNCTUATION).
    int drawX = cellX;
    int drawY = cellY + uprightYAdjust + halfShift;
    if (flipped) {
      // Set upright against its text's nature: a Latin letter or a digit given a full
      // cell, or a run combined into one. Centre it on the cell whatever its width, so
      // a three-digit tate-chu-yoko overhangs both sides evenly instead of one.
      const int advance = renderer.getTextAdvanceX(fontId, word, drawStyle(i));
      drawX += (cellWidth - advance) / 2;
    } else if (punct != nullptr) {
      drawX += cellWidth * punct->dxEighths / 8;
      drawY += cellWidth * punct->dyEighths / 8;
    } else if (VerticalTextUtils::isSmallKana(cp)) {
      // The face of a small kana belongs against the right of its cell in
      // vertical writing and against the bottom in horizontal (JLREQ 2.1.2
      // note 1). Fonts ship the horizontal placement, so a column of them
      // drawn as-is reads as a row of characters leaning off the column axis.
      // Only the x moves: the spec keeps them centred top to bottom, and the
      // advance is untouched, so column breaks, ruby and line spacing hold.
      drawX += cellWidth * VerticalTextUtils::SMALL_KANA_DX_EIGHTHS / 8;
    } else if (isTateChuYokoToken(word)) {
      // Tate-chu-yoko sets its run upright inside one cell, which the layout reserved
      // at a full em. Two half-width digits fill that exactly, but a lone digit covers
      // half of it, and a proportional pair like "!?" is narrower still (26.6 px against
      // a 33.3 px cell in NotoSansJP) -- all of which would hug the cell's left edge,
      // off the column's axis. Centre whatever comes out narrower than the cell.
      const int advance = renderer.getTextAdvanceX(fontId, word, drawStyle(i));
      if (advance < cellWidth) {
        drawX += (cellWidth - advance) / 2;
      }
    } else if (cp < 0x3000) {
      // Upright symbols that are not CJK are drawn from proportional glyphs: § © ® ± ¼ ×
      // are a fraction of the em cell the column reserved, and left at the cell's left
      // edge they read as leaning off the column axis -- ® showed up left of centre on the
      // device. Same centring tate-chu-yoko gets above, for the same reason. Gated on the
      // codepoint rather than measured unconditionally so a page of kanji, where the
      // advance always equals the cell, does not pay a metric lookup per character on
      // every one of the ~20 passes an antialiased page makes.
      const int advance = renderer.getTextAdvanceX(fontId, word, drawStyle(i));
      if (advance > 0 && advance < cellWidth) {
        drawX += (cellWidth - advance) / 2;
      }
    }

    renderer.drawText(fontId, drawX, drawY, word, true, drawStyle(i));
  }
  flushVerticalDecorations();

  // Ruby is placed in a pass of its own, and needs two things the body's pass cannot give
  // it. A group has to clear the one above -- a reading longer than what it annotates
  // overhangs its group at both ends, so neighbours collide -- and it has to leave the
  // groups below room to reach the foot of the column, or the last of them is drawn under
  // the status bar, where ruby is not misplaced but gone.
  //
  // The two pull opposite ways and neither can be answered on its own. Pushing only
  // downward piles the overflow at the foot; pushing only upward piles it at the head,
  // which is where the device showed it -- two eleven-character readings on two-character
  // bases, overprinted at the top of a column.
  //
  // Both fit in two running totals, no table of positions needed, because how far a
  // reading runs does not depend on what it annotates. Count the column's readings once,
  // then walk them from the top: what is still to be placed below is room this group may
  // not take, and the foot of the column less that room is the lowest it may end.
#ifdef INPUT_DIAG
  vBodyMs += static_cast<uint32_t>(millis() - vBodyStart);
#endif

  if (blockHasRuby) {
#ifdef INPUT_DIAG
    const uint32_t vRubyMeasureStart = millis();
#endif
    int rubyTotalExtent = 0;
    for (uint16_t i = 0; i < numWords; i++) {
      if (i >= rubyTexts.size() || rubyTexts[i].empty() || (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) != 0) {
        continue;
      }
      selectFace(i);
      rubyTotalExtent += rubyRunSpan(renderer, fontId, rubyTexts[i].c_str(), cellWidth / 2) + RUBY_GROUP_GAP;
    }

#ifdef INPUT_DIAG
    vRubyMeasureMs += static_cast<uint32_t>(millis() - vRubyMeasureStart);
    const uint32_t vRubyDrawStart = millis();
#endif
    int rubyPlacedExtent = 0;
    int prevRubyFoot = INT_MIN;
    for (uint16_t i = 0; i < numWords; i++) {
      if (i >= rubyTexts.size() || rubyTexts[i].empty() || (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) != 0) {
        continue;
      }
      selectFace(i);
      // A ruby glyph is half-width, so it sits in the half cell just right of its base.
      const int rubyCellWidth = cellWidth / 2;
      const int cellX = xposArr[i] + x;
#ifdef INPUT_DIAG
      vRubyGroups++;
#endif
      // Ruby runs down the column beside the body. A CJK ruby is stacked a glyph at a
      // time like the body is -- one drawText for the whole string would lay it across
      // the column instead -- while a Latin one is turned clockwise and drawn as a single
      // run, which is both how Japanese typesetting sets it and what keeps it legible.
      uint16_t groupWords = 1;
      while (i + groupWords < numWords && (wordStyle(i + groupWords) & EpdFontFamily::RUBY_CONTINUE) != 0) {
        groupWords++;
      }
      // Span the group along the column from the first cell's top to the last cell's
      // bottom, taken from the stacking positions the layout already computed rather
      // than re-summing advances -- ypos carries the inter-cell spacing too.
      const int groupTop = yposArr[i] + y;
      const uint16_t lastWord = i + groupWords - 1;
      const int lastAdvance = wordAdvance(lastWord);
      const int groupSpan = (yposArr[lastWord] + y + lastAdvance) - groupTop;

      const bool rubySideways = isSidewaysRuby(rubyTexts[i].c_str());
      const int rubyX = cellX + cellWidth;
      const int rubySpan = rubyRunSpan(renderer, fontId, rubyTexts[i].c_str(), rubyCellWidth);
      int rubyCursorY = groupTop + (groupSpan - rubySpan) / 2;

      // The earliest this group may start: clear of the one above, and not above the head
      // of the column. Japanese typography answers the overhang at a column's ends the
      // same way (JIS X 4051) -- ruby that would overhang the line start is set flush with
      // it instead of centred.
      int rubyEarliest = columnTop;
      if (prevRubyFoot != INT_MIN && prevRubyFoot + RUBY_GROUP_GAP > rubyEarliest) {
        rubyEarliest = prevRubyFoot + RUBY_GROUP_GAP;
      }
      if (rubyCursorY < rubyEarliest) rubyCursorY = rubyEarliest;

      if (columnEnd > columnTop) {
        // ...and the latest it may end: far enough above the foot for everything still to
        // be placed below it, packed tight.
        const int roomBelow = rubyTotalExtent - rubyPlacedExtent - (rubySpan + RUBY_GROUP_GAP);
        const int latestEnd = columnEnd - roomBelow;
        if (rubyCursorY + rubySpan > latestEnd) {
          // Never past the earliest, though. A column can carry more ruby than it has room
          // for -- two eleven-character readings and three more in fourteen cells is over
          // its length before anything is placed -- and then no arrangement satisfies both
          // bounds. Keeping clear of the group above is the one to hold: readings that
          // overprint are readable as neither, while the overflow at the foot is at worst
          // a tail that runs under the status bar.
          rubyCursorY = (latestEnd - rubySpan > rubyEarliest) ? latestEnd - rubySpan : rubyEarliest;
        }
      }
      prevRubyFoot = rubyCursorY + rubySpan;
      rubyPlacedExtent += rubySpan + RUBY_GROUP_GAP;

      if (rubySideways) {
        renderer.drawTextSideways(fontId, rubyX, rubyCursorY, rubyTexts[i].c_str(), rubyCellWidth, true,
                                  EpdFontFamily::SUP);
      } else {
        const auto* rp = reinterpret_cast<const unsigned char*>(rubyTexts[i].c_str());
        while (*rp != '\0') {
          const unsigned char* cpStart = rp;
          if (utf8NextCodepoint(&rp) == 0) break;
          const size_t cpLen = static_cast<size_t>(rp - cpStart);
          // A UTF-8 sequence is at most 4 bytes; a longer step means a malformed string.
          char glyph[5] = {};
          if (cpLen == 0 || cpLen >= sizeof(glyph)) break;
          memcpy(glyph, cpStart, cpLen);

          // Ruby is set in the column, so its punctuation needs turning and shifting for
          // the column exactly as the body's does -- an ー left upright in a katakana
          // reading is as wrong there as it is in the text it annotates. The body's own
          // table and the same two cases answer it, on the ruby cell instead of the full
          // one. Sideways drawing scales for SUP, so the rotating case is the same call.
          const auto* gp = reinterpret_cast<const unsigned char*>(glyph);
          const uint32_t gcp = utf8NextCodepoint(&gp);
          const VerticalTextUtils::PunctuationOffset* rubyPunct = VerticalTextUtils::getVerticalPunctuationOffset(gcp);

          if (rubyPunct != nullptr && rubyPunct->rotate) {
            renderer.drawTextSideways(fontId, rubyX, rubyCursorY, glyph, rubyCellWidth, true, EpdFontFamily::SUP);
            rubyCursorY += rubyCellWidth;
            continue;
          }

          // drawText always offsets by the full ascender, even for a half-scale SUP glyph.
          int rubyDrawX = rubyX;
          int rubyDrawY = rubyCursorY + uprightBaseline(rubyCellWidth) - ascender;
          if (rubyPunct != nullptr) {
            rubyDrawX += rubyCellWidth * rubyPunct->dxEighths / 8;
            rubyDrawY += rubyCellWidth * rubyPunct->dyEighths / 8;
          } else {
            // The stack steps down the column on the half-em cell, but each glyph is drawn
            // from that cell's left edge, and a proportional one does not fill it. A thin
            // letter then sits off the axis the rest of the ruby runs along -- an 'I' among
            // 'A' and 'S' reads as pushed left, because it is. Centre whatever comes out
            // narrower than the cell, the same way the body centres a tate-chu-yoko run in
            // its own. Kana and kanji are unaffected: halved by SUP they are the cell.
            const int glyphAdvance = renderer.getTextAdvanceX(fontId, glyph, EpdFontFamily::SUP);
            if (glyphAdvance < rubyCellWidth) {
              rubyDrawX += (rubyCellWidth - glyphAdvance) / 2;
            }
          }
          renderer.drawText(fontId, rubyDrawX, rubyDrawY, glyph, true, EpdFontFamily::SUP);
          rubyCursorY += rubyCellWidth;
        }
      }
    }
#ifdef INPUT_DIAG
    vRubyDrawMs += static_cast<uint32_t>(millis() - vRubyDrawStart);
#endif
  }
}

bool TextBlock::hasRuby() const {
  for (const auto& rt : rubyTexts) {
    if (!rt.empty()) return true;
  }
  return false;
}

bool TextBlock::setWordFonts(const uint8_t* slots, const int32_t (&fonts)[MAX_WORD_FONTS]) {
  wordFontData = makeUniqueNoThrow<uint8_t[]>(sizeof(fonts) + numWords);
  if (!wordFontData) return false;
  memcpy(wordFontData.get(), fonts, sizeof(fonts));
  memcpy(wordFontData.get() + sizeof(fonts), slots, numWords);
  return true;
}

int TextBlock::renderFontId(const GfxRenderer& renderer, const int fontId, const int sectionFontId) {
  return fontId == sectionFontId || renderer.ensureFontLoaded(fontId) ? fontId : sectionFontId;
}

int TextBlock::wordFontId(const uint16_t i, const int sectionFontId) const {
  if (!wordFontData) return blockFontId(sectionFontId);
  const uint8_t slot = wordFontData[sizeof(int32_t) * MAX_WORD_FONTS + i] & ~SMALL_CAPS_SLOT_FLAG;
  if (slot == 0) return blockFontId(sectionFontId);
  int32_t font = 0;
  memcpy(&font, wordFontData.get() + sizeof(int32_t) * (slot - 1), sizeof(font));
  return font;
}

int TextBlock::lineAscent(const GfxRenderer& renderer, const int sectionFontId) const {
  int ascent = renderer.getFontAscenderSize(renderFontId(renderer, blockFontId(sectionFontId), sectionFontId));
  if (!wordFontData) return ascent;
  for (uint8_t slot = 0; slot < MAX_WORD_FONTS; ++slot) {
    int32_t font = 0;
    memcpy(&font, wordFontData.get() + sizeof(int32_t) * slot, sizeof(font));
    if (font != 0) ascent = std::max(ascent, renderer.getFontAscenderSize(renderFontId(renderer, font, sectionFontId)));
  }
  return ascent;
}

int TextBlock::wordYOffset(const GfxRenderer& renderer, const int sectionFontId, const uint16_t i) const {
  if (!wordFontData) return 0;
  return lineAscent(renderer, sectionFontId) -
         renderer.getFontAscenderSize(renderFontId(renderer, wordFontId(i, sectionFontId), sectionFontId));
}

int TextBlock::extraAscent(const GfxRenderer& renderer, const int sectionFontId) const {
  if (!wordFontData) return 0;
  return lineAscent(renderer, sectionFontId) -
         renderer.getFontAscenderSize(renderFontId(renderer, blockFontId(sectionFontId), sectionFontId));
}

int TextBlock::guidelineOffset(const GfxRenderer& renderer, const int sectionFontId) const {
  const auto isBlank = [this] {
    for (uint16_t i = 0; i < numWords; ++i) {
      const auto* cursor = reinterpret_cast<const unsigned char*>(wordText(i));
      while (const uint32_t cp = utf8NextCodepoint(&cursor)) {
        // U+3000 is the ideographic space; U+2000-U+200A are the en, em and thinner spaces.
        if (cp != ' ' && cp != 0x3000 && (cp < 0x2000 || cp > 0x200A)) return false;
      }
    }
    return true;
  };
  // Guidelines run under horizontal lines; a vertical column has none.
  if (isVertical || blockStyle.isHeading || isBlank()) return 0;
  const int ascent = lineAscent(renderer, sectionFontId);
  const int fontId = renderFontId(renderer, blockFontId(sectionFontId), sectionFontId);
  // A quarter em below the baseline clears most descenders and, except at tight spacing, the next line's letters.
  return getRubyShift(ascent) + ascent + renderer.getLineHeight(fontId, 0.25f);
}

void TextBlock::render(const GfxRenderer& renderer, const int sectionFontId, const int x, const int y) const {
  if (!isValid) {
    LOG_ERR("TXB", "Render skipped: invalid block");
    return;
  }
  if (isVertical) {
    renderVertical(renderer, sectionFontId, x, y);
    return;
  }

  // A sized variant that can no longer be loaded falls back to the section font.
  const int fontId = renderFontId(renderer, blockFontId(sectionFontId), sectionFontId);
  const int8_t tracking = blockStyle.characterSpacing;

  const bool scanning = renderer.isFontCacheScanning();
  // Words in other sizes share the baseline set by the line's tallest font.
  const int ascender = lineAscent(renderer, sectionFontId);
  // Loop-invariant: hoisted out of the word loop so rubyTexts is scanned once,
  // not once per word.
  const int rubyShift = getRubyShift(ascender);

  // Grayscale strip passes render the whole page once per strip band, and each
  // out-of-band word would still run shaping and measurement before the
  // per-glyph cull drops it. Skip the entire line when its ink cannot reach the
  // active band; the query is always true outside strip mode, so full-page
  // passes are unaffected. Ruby hangs above the line top by its shift, and the
  // band below covers a full descent margin, so it over-approximates the ink.
  // A CenterRaised combining mark is lifted until its bottom clears the base
  // glyph's top by MIN_GAP_PX (raiseAboveBase), and a mark's ink can reach the
  // ascender, so line ink can rise that far above the line top too. The box
  // spans the full width: a negative text-indent puts ink left of x, and in
  // portrait the strip bands run along logical X.
  const int topOverhang = rubyShift + ascender + combiningMark::MIN_GAP_PX;
  if (!renderer.glyphIntersectsStrip(0, y - topOverhang, renderer.getScreenWidth(), y + rubyShift + 2 * ascender)) {
    return;
  }

  // Resolve ruby positions. Layout (extractLine) has already reserved extraStartOffset on the
  // left and extraEndOffset on the right, so the centered rubyX is always within the page margins.
  struct RubyDrawInfo {
    int x = 0;  // spread == 0: centered x. spread > 0: left edge of the base text.
    std::string_view text;
    BidiUtils::BidiBaseDir baseDir{};
    // ruby-align: space-around. >0 when the ruby is narrower than its base: the width difference
    // to distribute over the ruby tokens. 0 means plain centering.
    int spread = 0;
    // Gap before the first and after the last ruby token. Uncapped it is spread / 2n, but it is
    // limited to half a base character; the inner gaps absorb the remainder.
    int edge = 0;
    std::vector<size_t> breaks;  // token boundaries inside `text` (see CjkBreaks)
  };
  // Copies ruby token k of s (tokens are delimited by br) into out.
  const auto rubyToken = [](std::string_view s, const std::vector<size_t>& br, const size_t k, std::string& out) {
    const size_t b = k == 0 ? 0 : br[k - 1];
    const size_t e = k == br.size() ? s.size() : br[k];
    out.assign(s.data() + b, e - b);
  };
  const bool blockHasRuby = hasRuby();
  std::vector<RubyDrawInfo> rubies;
  if (blockHasRuby && !scanning) {
    rubies.resize(numWords);
    for (uint16_t i = 0; i < numWords; i++) {
      if (i < rubyTexts.size() && !rubyTexts[i].empty() && (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
        int groupWordCount = 1;
        while (i + groupWordCount < numWords && (wordStyle(i + groupWordCount) & EpdFontFamily::RUBY_CONTINUE) != 0) {
          groupWordCount++;
        }
        // Whole-string width: the same measure layout uses to decide whether the ruby overhangs.
        const int rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[i].c_str(), EpdFontFamily::SUP, tracking);
        const int leaderWordX = xposArr[i] + x;
        const auto baseDir =
            static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(wordText(i), blockStyle.isRtl ? 1 : 0));

        const int lastWordIdx = i + groupWordCount - 1;
        const int lastWordWidth =
            renderer.getTextAdvanceX(fontId, laidOutWord(lastWordIdx), wordStyle(lastWordIdx), tracking);
        const int groupActualWidth = (xposArr[lastWordIdx] + lastWordWidth) - xposArr[i];

        RubyDrawInfo& info = rubies[i];
        info.text = rubyTexts[i];
        info.baseDir = baseDir;
        info.x = leaderWordX - (rubyWidth - groupActualWidth) / 2;  // default: centered

        // CSS Ruby ruby-align: space-around. When the ruby is narrower than its base, the free space is
        // split so that each gap between ruby characters is twice the gap at either end; the centers
        // still coincide. A ruby with a single token (e.g. Latin text) degenerates to centering.
        if (rubyWidth < groupActualWidth) {
          auto breaks = CjkBreaks::characterBreakByteOffsets(rubyTexts[i]);
          if (!breaks.empty()) {
            int tokenSum = 0;
            std::string tok;
            for (size_t k = 0; k <= breaks.size(); ++k) {
              rubyToken(info.text, breaks, k, tok);
              tokenSum += renderer.getTextAdvanceX(fontId, tok.c_str(), EpdFontFamily::SUP, tracking);
            }
            if (tokenSum < groupActualWidth) {
              // Count base characters (UTF-8 lead bytes) to get the average base character width.
              int baseChars = 0;
              for (int k = 0; k < groupWordCount; ++k) {
                for (const char* p = wordText(i + k); *p; ++p) {
                  if ((static_cast<uint8_t>(*p) & 0xC0) != 0x80) baseChars++;
                }
              }
              baseChars = std::max(baseChars, 1);
              // CSS Ruby: the start/end spacing is capped at half the size of one base character.
              const int edgeCap = groupActualWidth / (2 * baseChars);

              const int n = static_cast<int>(breaks.size()) + 1;
              info.x = leaderWordX;
              info.spread = groupActualWidth - tokenSum;
              info.edge = std::min(info.spread / (2 * n), edgeCap);
              info.breaks = std::move(breaks);
            }
          }
        }
        i += groupWordCount - 1;
      }
    }
  }

  struct DecorationLineTracker {
    EpdFontFamily::Style style;
    int startX = -1;
    int endX = -1;
    int yPos = 0;

    bool active() const { return startX != -1; }
    void reset() {
      startX = -1;
      endX = -1;
      yPos = 0;
    }
  };

  DecorationLineTracker decorationLines[] = {
      {EpdFontFamily::UNDERLINE},
      {EpdFontFamily::STRIKETHROUGH},
  };

  const auto flushDecoration = [&](DecorationLineTracker& line) {
    if (line.active()) {
      renderer.drawLine(line.startX, line.yPos, line.endX, line.yPos, 2, true);
      line.reset();
    }
  };
  const auto flushDecorations = [&]() {
    for (auto& line : decorationLines) {
      flushDecoration(line);
    }
  };

  for (uint16_t i = 0; i < numWords; i++) {
    const char* word = wordText(i);
    const uint8_t boundary = focusBoundary(i);
    const GfxRenderer::LaidOutText laidOut = laidOutWord(i);
    const int wordX = xposArr[i] + x;
    const EpdFontFamily::Style currentStyle = wordStyle(i);
    const auto baseDir =
        static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(word, blockStyle.isRtl ? 1 : 0));
    const int wordFont = wordFontData ? renderFontId(renderer, wordFontId(i, sectionFontId), sectionFontId) : fontId;
    const int wordAscender = wordFont == fontId && !wordFontData ? ascender : renderer.getFontAscenderSize(wordFont);

    // SUP/SUB shift the baseline passed to drawText; the glyph is also scaled 50% inside
    // drawText, so these offsets are chosen relative to the full-size ascender:
    //   SUP: raise by 40% of ascender — sits clearly above the cap-height
    //   SUB: lower by 25% of ascender — descends below baseline without clashing with ascenders below
    int wordY = y + rubyShift + (ascender - wordAscender);
    if ((currentStyle & EpdFontFamily::SUP) != 0) {
      wordY -= ascender * 2 / 5;
    } else if ((currentStyle & EpdFontFamily::SUB) != 0) {
      wordY += ascender / 4;
    }

    const int drawX = wordX;

    if (boundary > 0) {
      // Place the logical prefix on the right for RTL words. Each run is reordered by drawText.
      // The bold prefix is bounded to 9 codepoints by the clamp on targetBoldChars in
      // ParsedText::addWord; 9 UTF-8 codepoints occupy at most 9 * 4 = 36 bytes, +1 for null = 37.
      // The split offset is computed at cache-creation time to avoid font metric lookups at render time.
      static constexpr size_t MAX_FOCUS_PREFIX_BYTES = 9 * 4 + 1;
      char boldBuf[40];
      static_assert(sizeof(boldBuf) >= MAX_FOCUS_PREFIX_BYTES,
                    "boldBuf too small for max focus prefix (9 codepoints * 4 UTF-8 bytes + null)");
      const auto boldStyle = static_cast<EpdFontFamily::Style>(currentStyle | EpdFontFamily::BOLD);
      const size_t boldLen =
          std::min<size_t>({static_cast<size_t>(boundary), static_cast<size_t>(wordTextLen(i)), sizeof(boldBuf) - 1});
      memcpy(boldBuf, word, boldLen);
      boldBuf[boldLen] = '\0';
      // Numeric runs keep LTR order even inside an RTL paragraph. Match layout.
      const bool rtl = BidiUtils::startsWithRtl(word);
      const int prefixX = drawX + (rtl ? focusSplitXArr[i] : 0);
      const int suffixX = drawX + (rtl ? 0 : focusSplitXArr[i]);
      renderer.drawText(wordFont, prefixX, wordY, boldBuf, true, boldStyle, baseDir, tracking);
      renderer.drawText(wordFont, suffixX, wordY, word + boldLen, true, currentStyle, baseDir, tracking);
    } else {
      renderer.drawText(wordFont, drawX, wordY, laidOut, true, currentStyle, baseDir, tracking);
    }

    // Horizontal ruby text rendering
    if (blockHasRuby && i < rubyTexts.size() && !rubyTexts[i].empty() &&
        (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
      if (scanning) {
        renderer.drawText(fontId, 0, 0, rubyTexts[i].c_str(), true, EpdFontFamily::SUP);
      } else {
        const int rubyY = wordY - ascender;
        const RubyDrawInfo& ruby = rubies[i];
        if (ruby.spread == 0) {
          renderer.drawText(fontId, ruby.x, rubyY, rubyTexts[i].c_str(), true, EpdFontFamily::SUP, ruby.baseDir,
                            tracking);
        } else {
          // The edge gap is capped (see layout), so the remaining space is split evenly over the n-1
          // gaps between tokens. Token k starts after the edge gap plus k inner gaps. Computed from k
          // rather than by accumulating a rounded gap, so rounding error does not build up.
          const int n = static_cast<int>(ruby.breaks.size()) + 1;  // n >= 2 here
          const int innerTotal = ruby.spread - 2 * ruby.edge;
          int pen = 0;
          std::string tok;
          for (int k = 0; k < n; ++k) {
            const int tokenIndex = ruby.baseDir == BidiUtils::BidiBaseDir::RTL ? n - 1 - k : k;
            rubyToken(ruby.text, ruby.breaks, static_cast<size_t>(tokenIndex), tok);
            const int gx = ruby.x + pen + ruby.edge + (innerTotal * k + (n - 1) / 2) / (n - 1);
            renderer.drawText(fontId, gx, rubyY, tok.c_str(), true, EpdFontFamily::SUP, ruby.baseDir, tracking);
            pen += renderer.getTextAdvanceX(fontId, tok.c_str(), EpdFontFamily::SUP, tracking);
          }
        }
      }
    }

    if (scanning) {
      continue;
    }

    if (EpdFontFamily::hasTextDecoration(currentStyle)) {
      int lineStartX = drawX;
      int lineWidth = renderer.getTextAdvanceX(wordFont, laidOut, currentStyle, tracking, baseDir,
                                               GfxRenderer::TextMeasureMode::Rendered);

      // Do not decorate the synthetic em-space used for paragraph indentation.
      const auto startsWithEmSpace = [](const char* s) {
        return static_cast<uint8_t>(s[0]) == 0xE2 && static_cast<uint8_t>(s[1]) == 0x80 &&
               static_cast<uint8_t>(s[2]) == 0x83;
      };
      if (wordTextLen(i) >= 3 && startsWithEmSpace(word)) {
        const char* visibleDisplay =
            laidOut.display && startsWithEmSpace(laidOut.display) ? laidOut.display + 3 : nullptr;
        const GfxRenderer::LaidOutText visibleText{word + 3, visibleDisplay};
        lineStartX += renderer.getTextAdvanceX(wordFont, "\xe2\x80\x83", currentStyle, tracking, baseDir,
                                               GfxRenderer::TextMeasureMode::Rendered);
        lineWidth = renderer.getTextAdvanceX(wordFont, visibleText, currentStyle, tracking, baseDir,
                                             GfxRenderer::TextMeasureMode::Rendered);
      }

      for (auto& line : decorationLines) {
        if ((currentStyle & line.style) == 0) {
          flushDecoration(line);
          continue;
        }

        int offset = 2;
        if (line.style == EpdFontFamily::STRIKETHROUGH) {
          int32_t advance = 0;
          int height = 0;
          const bool smallCaps = (currentStyle & EpdFontFamily::SMALL_CAPS) != 0;
          if (!renderer.getCodepointMetrics(wordFont, smallCaps ? 'X' : 'x', currentStyle, advance, height) ||
              height <= 0) {
            height = wordAscender * 2 / 3;
          }
          if ((currentStyle & (EpdFontFamily::SUP | EpdFontFamily::SUB)) != 0) {
            height = (height + 1) / 2;
          } else if (smallCaps) {
            height = (height * 3 + 3) / 4;
          }
          offset = -std::max(1, height / 2);
        }
        const int lineY = wordY + wordAscender + offset;
        if (line.active() && line.yPos != lineY) {
          flushDecoration(line);
        }
        if (!line.active()) {
          line.startX = lineStartX;
          line.yPos = lineY;
        }
        line.endX = lineStartX + lineWidth;
      }
    } else {
      flushDecorations();
    }
  }
  flushDecorations();
}

bool TextBlock::serialize(HalFile& file) const {
  if (!isValid) {
    LOG_ERR("TXB", "Serialization failed: invalid block");
    return false;
  }

  // Word data: scalars, then the arena verbatim -- its in-memory layout is
  // exactly the on-disk layout (see TextBlock.h), so one write covers all
  // per-word arrays and the text blob.
  serialization::writePod(file, numWords);
  serialization::writePod(
      file, static_cast<uint8_t>((focusPresent ? FLAG_FOCUS : 0) | (displayPresent ? FLAG_DISPLAY : 0) |
                                 (blockStyle.isHeading ? FLAG_HEADING : 0) | (isVertical ? FLAG_VERTICAL : 0)));
  serialization::writePod(file, textBytes);
  serialization::writePod(file, paragraphStartWord);
  if (displayPresent) {
    serialization::writePod(file, displayBytes);
  }
  if (isVertical) {
    serialization::writePod(file, vertCellWidth);
  }
  if (numWords > 0) {
    const size_t size = arenaSize(numWords, focusPresent, isVertical, textBytes, displayPresent, displayBytes);
    if (file.write(arena.get(), size) != size) {
      LOG_ERR("TXB", "Serialization failed: arena write (%u bytes)", static_cast<uint32_t>(size));
      return false;
    }
  }

  // Ruby text data
  for (size_t i = 0; i < numWords; i++) {
    serialization::writeString(file, (i < rubyTexts.size()) ? rubyTexts[i] : std::string());
  }

  // Style (alignment + margins/padding/indent)
  serialization::writePod(file, blockStyle.alignment);
  serialization::writePod(file, blockStyle.textAlignDefined);
  serialization::writePod(file, blockStyle.marginTop);
  serialization::writePod(file, blockStyle.marginBottom);
  serialization::writePod(file, blockStyle.marginLeft);
  serialization::writePod(file, blockStyle.marginRight);
  serialization::writePod(file, blockStyle.paddingTop);
  serialization::writePod(file, blockStyle.paddingBottom);
  serialization::writePod(file, blockStyle.paddingLeft);
  serialization::writePod(file, blockStyle.paddingRight);
  serialization::writePod(file, blockStyle.textIndent);
  serialization::writePod(file, blockStyle.textIndentDefined);
  serialization::writePod(file, blockStyle.isRtl);
  serialization::writePod(file, blockStyle.directionDefined);
  serialization::writePod(file, blockStyle.characterSpacing);
  serialization::writePod(file, blockStyle.fontId);

  // Per-word fonts: a flag, then the font table and one slot per word.
  const uint8_t hasWordFonts = wordFontData ? 1 : 0;
  serialization::writePod(file, hasWordFonts);
  if (hasWordFonts) {
    const size_t size = sizeof(int32_t) * MAX_WORD_FONTS + numWords;
    if (file.write(wordFontData.get(), size) != size) {
      LOG_ERR("TXB", "Serialization failed: word fonts");
      return false;
    }
  }

  return true;
}

std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile& file) {
  uint16_t wc;
  uint8_t flags;
  uint16_t textBytes;
  uint16_t paragraphStartWord;
  uint16_t displayBytes = 0;
  serialization::readPod(file, wc);
  serialization::readPod(file, flags);
  serialization::readPod(file, textBytes);
  serialization::readPod(file, paragraphStartWord);
  const bool hasDisplay = (flags & FLAG_DISPLAY) != 0;
  if (hasDisplay) {
    serialization::readPod(file, displayBytes);
  }
  if ((flags & ~(FLAG_FOCUS | FLAG_DISPLAY | FLAG_HEADING | FLAG_VERTICAL)) != 0 || (hasDisplay && wc == 0)) {
    LOG_ERR("TXB", "Deserialization failed: bad flags 0x%02X", flags);
    return nullptr;
  }

  // Sanity checks: cap the arena allocation and reject impossible geometry
  // (every word carries at least its NUL terminator).
  if (wc > 10000 || (paragraphStartWord != UINT16_MAX && paragraphStartWord >= wc)) {
    LOG_ERR("TXB", "Deserialization failed: word count %u exceeds maximum", wc);
    return nullptr;
  }
  if ((wc == 0 && textBytes != 0) || (wc > 0 && textBytes < wc)) {
    LOG_ERR("TXB", "Deserialization failed: bad text size %u for %u words", textBytes, wc);
    return nullptr;
  }

  std::unique_ptr<TextBlock> block(new (std::nothrow) TextBlock());
  if (!block) {
    LOG_ERR("TXB", "OOM: TextBlock");
    return nullptr;
  }
  block->numWords = wc;
  block->textBytes = textBytes;
  block->paragraphStartWord = paragraphStartWord;
  block->displayBytes = displayBytes;
  block->focusPresent = (flags & FLAG_FOCUS) != 0;
  block->displayPresent = hasDisplay;
  block->isVertical = (flags & FLAG_VERTICAL) != 0;
  if (block->isVertical) {
    serialization::readPod(file, block->vertCellWidth);
  }

  if (wc > 0) {
    const size_t size = arenaSize(wc, block->focusPresent, block->isVertical, textBytes, hasDisplay, displayBytes);
    block->arena = makeUniqueNoThrow<uint8_t[]>(size);
    if (!block->arena) {
      LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
      return nullptr;
    }
    if (file.read(block->arena.get(), size) != size) {
      LOG_ERR("TXB", "Deserialization failed: arena read (%u bytes)", static_cast<uint32_t>(size));
      return nullptr;
    }
    block->bindArenaPointers();

    // Validate offsets before anything dereferences wordText(): offset 0 first,
    // strictly increasing, in bounds, and every word NUL-terminated (word i ends
    // at the byte before offset i+1; the last word at the last text byte).
    const uint16_t* textOff = block->textOffArr;
    const char* text = block->textArr;
    if (textOff[0] != 0 || text[textBytes - 1] != '\0') {
      LOG_ERR("TXB", "Deserialization failed: corrupt text layout");
      return nullptr;
    }
    for (uint16_t i = 1; i < wc; i++) {
      if (textOff[i] <= textOff[i - 1] || textOff[i] >= textBytes || text[textOff[i] - 1] != '\0') {
        LOG_ERR("TXB", "Deserialization failed: corrupt word offset %u", i);
        return nullptr;
      }
    }
    // Display offsets: each either absent or the start of a NUL-terminated
    // entry inside the display region.
    if (hasDisplay) {
      const uint16_t* displayOff = block->displayOffsets();
      const char* display = block->displayText();
      if (displayBytes == 0 || display[displayBytes - 1] != '\0') {
        LOG_ERR("TXB", "Deserialization failed: corrupt display layout");
        return nullptr;
      }
      for (uint16_t i = 0; i < wc; i++) {
        const uint16_t off = displayOff[i];
        if (off == NO_DISPLAY) continue;
        if (off >= displayBytes || (off > 0 && display[off - 1] != '\0')) {
          LOG_ERR("TXB", "Deserialization failed: corrupt display offset %u", i);
          return nullptr;
        }
      }
    }
  }

  // Ruby text data. Ruby is a CJK feature, so for nearly every book every entry here
  // is the empty string. Materializing the vector regardless costs wordCount * 24 bytes
  // (sizeof(std::string)) plus a heap block per line, held for as long as the page is
  // resident -- several KB of DRAM on a full page, none of it ever read. An empty
  // rubyTexts is already the "no ruby" representation: hasRuby() reports false and every
  // other reader is guarded by `i < rubyTexts.size()`, so allocate lazily and only once a
  // non-empty annotation actually shows up.
  //
  // `scratch` is reused across words: readString() resizes it to the incoming length and
  // overwrites every byte, so a moved-from value carries nothing into the next iteration.
  std::string scratch;
  for (uint16_t i = 0; i < wc; i++) {
    if (!serialization::readString(file, scratch)) {
      LOG_ERR("TXB", "Deserialization failed: corrupt ruby-text length for word %u", i);
      return nullptr;
    }
    if (scratch.empty()) continue;
    if (block->rubyTexts.empty()) {
      block->rubyTexts.resize(wc);
    }
    block->rubyTexts[i] = std::move(scratch);
  }

  // Style (alignment + margins/padding/indent)
  BlockStyle& blockStyle = block->blockStyle;
  serialization::readPod(file, blockStyle.alignment);
  serialization::readPod(file, blockStyle.textAlignDefined);
  serialization::readPod(file, blockStyle.marginTop);
  serialization::readPod(file, blockStyle.marginBottom);
  serialization::readPod(file, blockStyle.marginLeft);
  serialization::readPod(file, blockStyle.marginRight);
  serialization::readPod(file, blockStyle.paddingTop);
  serialization::readPod(file, blockStyle.paddingBottom);
  serialization::readPod(file, blockStyle.paddingLeft);
  serialization::readPod(file, blockStyle.paddingRight);
  serialization::readPod(file, blockStyle.textIndent);
  serialization::readPod(file, blockStyle.textIndentDefined);
  serialization::readPod(file, blockStyle.isRtl);
  serialization::readPod(file, blockStyle.directionDefined);
  serialization::readPod(file, blockStyle.characterSpacing);
  serialization::readPod(file, blockStyle.fontId);
  blockStyle.isHeading = (flags & FLAG_HEADING) != 0;

  uint8_t hasWordFonts = 0;
  serialization::readPod(file, hasWordFonts);
  if (hasWordFonts > 1) {
    LOG_ERR("TXB", "Deserialization failed: bad word font flag %u", hasWordFonts);
    return nullptr;
  }
  if (hasWordFonts) {
    const size_t size = sizeof(int32_t) * MAX_WORD_FONTS + wc;
    block->wordFontData = makeUniqueNoThrow<uint8_t[]>(size);
    if (!block->wordFontData || file.read(block->wordFontData.get(), size) != size) {
      LOG_ERR("TXB", "Deserialization failed: word fonts");
      return nullptr;
    }
    const uint8_t* slots = block->wordFontData.get() + sizeof(int32_t) * MAX_WORD_FONTS;
    for (uint16_t i = 0; i < wc; ++i) {
      const uint8_t slot = slots[i] & ~SMALL_CAPS_SLOT_FLAG;
      int32_t font = 1;
      if (slot > 0 && slot <= MAX_WORD_FONTS) {
        memcpy(&font, block->wordFontData.get() + sizeof(int32_t) * (slot - 1), sizeof(font));
      }
      if (slot > MAX_WORD_FONTS || font == 0) {
        LOG_ERR("TXB", "Deserialization failed: bad word font slot %u", slots[i]);
        return nullptr;
      }
    }
  }

  return block;
}
