#include "ChapterHtmlSlimParser.h"

#include <ComplexShaper.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryManager.h>
#include <Utf8.h>
#include <XmlParserUtils.h>
#include <expat.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <new>

#include "../../../../src/fontIds.h"
#include "../../../../src/util/InputDiag.h"
#include "../CjkBreaks.h"
#include "../InlineImageToken.h"
#include "../htmlEntities.h"
#include "Epub.h"
#include "Epub/Page.h"
#include "Epub/VisibleTextUtils.h"
#include "Epub/converters/ImageDecoderFactory.h"
#include "Epub/converters/ImageDimsProbe.h"
#include "Epub/converters/ImageToFramebufferDecoder.h"
#include "Epub/converters/PngStreamDecoder.h"
#include "Epub/hyphenation/HyphenationCommon.h"

// Minimum file size (in bytes) to show indexing popup - smaller chapters don't benefit from it
constexpr size_t MIN_SIZE_FOR_POPUP = 10 * 1024;  // 10KB
constexpr size_t PARSE_BUFFER_SIZE = 1024;

// This number comes from PR #73
// If we have > 750 words buffered up, perform the layout and consume out all but the last line
// There should be enough here to build out 1-2 full pages and doing this will free up a lot of
// memory.
// Spotted when reading Intermezzo, there are some really long text blocks in there.
constexpr size_t TEXT_BLOCK_SOFT_FLUSH_WORDS = 750;

// When CSS is enabled, flush earlier to save RAM. 320 is still more than enough to build a CJK
// page at font size 14
constexpr size_t TEXT_BLOCK_SOFT_FLUSH_WORDS_WITH_CSS = 320;

// Hard cap on the number of anchor IDs recorded per chapter. Legitimate navigation
// anchors (TOC entries, footnotes, cross-references) rarely exceed a few hundred per
// chapter. A runaway count usually means a converter injected machine-generated IDs on
// every text fragment (e.g. Kobo KePub spans). The cap prevents unbounded heap growth
// on resource-constrained devices (~380KB heap). TOC anchors bypass this cap.
constexpr size_t MAX_ANCHORS_PER_CHAPTER = 1024;

// Reuse serializable PageLine/PageHorizontalRule elements for a small grid.
constexpr int16_t TABLE_CELL_HORIZONTAL_PADDING = 4;
constexpr int16_t TABLE_ROW_SEPARATOR_GAP = 4;
constexpr uint8_t TABLE_ROW_SEPARATOR_THICKNESS = 1;
constexpr int16_t TABLE_MIN_CELL_WIDTH_LINE_HEIGHTS = 3;
// Characters a CJK table column keeps on one line, as far as all the columns fit.
constexpr int TABLE_CJK_COLUMN_CHARS = 6;

// Column pitch in vertical writing, as a multiple of the full-width cell, before the reader's
// line-spacing setting scales it. JLREQ 2.3 sets the line pitch as a ratio of the character
// size (body text runs about 1.5 to 1.75 em); the pitch used to be the font's own line height
// plus a quarter, which is not a fixed ratio at all -- BIZUDGothic_12 came out at 1.25 em and
// NotoSansJP_12 at 1.8 em from the same setting, so changing font silently changed how much
// text a page held. With the four line-spacing steps (0.95/1.0/1.1/1.2) this spans 1.43 to
// 1.8 em, which covers the range JLREQ describes.
constexpr float VERTICAL_COLUMN_PITCH_EM = 1.5f;
// Cap on the marks a single horizontal word gets. Japanese bouten runs are short; a longer
// word is almost always Latin, where the per-character annotation buys nothing and the
// spacer string would outweigh the word.
constexpr size_t MAX_EMPHASIS_CODEPOINTS_PER_WORD = 24;

constexpr const char* HEADER_TAGS[] = {"h1", "h2", "h3", "h4", "h5", "h6"};
constexpr const char* BLOCK_TAGS[] = {"p", "li", "div", "br", "blockquote", "ul", "ol", "pre", "figure"};
constexpr const char* BOLD_TAGS[] = {"b", "strong"};
constexpr const char* ITALIC_TAGS[] = {"i", "em"};
constexpr const char* UNDERLINE_TAGS[] = {"u", "ins"};
constexpr const char* LINETHROUGH_TAGS[] = {"del", "s", "strike"};
constexpr const char* IMAGE_TAGS[] = {"img", "image"};
bool isWhitespace(const char c) { return c == ' ' || c == '\r' || c == '\n' || c == '\t'; }

// CJK Compatibility Ideographs (U+F900-FAFF) -> the unified ideograph each one
// decomposes to, 0 where there is none or it lives outside the BMP (no reading face
// carries those). Publishers' typesetting systems reach for a compatibility codepoint
// to pin a particular glyph shape, but a face that never drew that shape has nothing
// there: BIZ UD has 蓮 U+F999 and neither 溺 U+F9EC nor 煉 U+F993, so a book using them
// drew the replacement box. The character is the same either way, so falling back to
// the unified form shows the word instead of a hole.
//
// 512 uint16 = 1 KB of flash, no RAM: the table is only read on the rare codepoint
// that lands in the block.
constexpr uint16_t CJK_COMPAT_UNIFIED[512] = {
    0x8C48, 0x66F4, 0x8ECA, 0x8CC8, 0x6ED1, 0x4E32, 0x53E5, 0x9F9C,  // U+F900
    0x9F9C, 0x5951, 0x91D1, 0x5587, 0x5948, 0x61F6, 0x7669, 0x7F85,  // U+F908
    0x863F, 0x87BA, 0x88F8, 0x908F, 0x6A02, 0x6D1B, 0x70D9, 0x73DE,  // U+F910
    0x843D, 0x916A, 0x99F1, 0x4E82, 0x5375, 0x6B04, 0x721B, 0x862D,  // U+F918
    0x9E1E, 0x5D50, 0x6FEB, 0x85CD, 0x8964, 0x62C9, 0x81D8, 0x881F,  // U+F920
    0x5ECA, 0x6717, 0x6D6A, 0x72FC, 0x90CE, 0x4F86, 0x51B7, 0x52DE,  // U+F928
    0x64C4, 0x6AD3, 0x7210, 0x76E7, 0x8001, 0x8606, 0x865C, 0x8DEF,  // U+F930
    0x9732, 0x9B6F, 0x9DFA, 0x788C, 0x797F, 0x7DA0, 0x83C9, 0x9304,  // U+F938
    0x9E7F, 0x8AD6, 0x58DF, 0x5F04, 0x7C60, 0x807E, 0x7262, 0x78CA,  // U+F940
    0x8CC2, 0x96F7, 0x58D8, 0x5C62, 0x6A13, 0x6DDA, 0x6F0F, 0x7D2F,  // U+F948
    0x7E37, 0x964B, 0x52D2, 0x808B, 0x51DC, 0x51CC, 0x7A1C, 0x7DBE,  // U+F950
    0x83F1, 0x9675, 0x8B80, 0x62CF, 0x6A02, 0x8AFE, 0x4E39, 0x5BE7,  // U+F958
    0x6012, 0x7387, 0x7570, 0x5317, 0x78FB, 0x4FBF, 0x5FA9, 0x4E0D,  // U+F960
    0x6CCC, 0x6578, 0x7D22, 0x53C3, 0x585E, 0x7701, 0x8449, 0x8AAA,  // U+F968
    0x6BBA, 0x8FB0, 0x6C88, 0x62FE, 0x82E5, 0x63A0, 0x7565, 0x4EAE,  // U+F970
    0x5169, 0x51C9, 0x6881, 0x7CE7, 0x826F, 0x8AD2, 0x91CF, 0x52F5,  // U+F978
    0x5442, 0x5973, 0x5EEC, 0x65C5, 0x6FFE, 0x792A, 0x95AD, 0x9A6A,  // U+F980
    0x9E97, 0x9ECE, 0x529B, 0x66C6, 0x6B77, 0x8F62, 0x5E74, 0x6190,  // U+F988
    0x6200, 0x649A, 0x6F23, 0x7149, 0x7489, 0x79CA, 0x7DF4, 0x806F,  // U+F990
    0x8F26, 0x84EE, 0x9023, 0x934A, 0x5217, 0x52A3, 0x54BD, 0x70C8,  // U+F998
    0x88C2, 0x8AAA, 0x5EC9, 0x5FF5, 0x637B, 0x6BAE, 0x7C3E, 0x7375,  // U+F9A0
    0x4EE4, 0x56F9, 0x5BE7, 0x5DBA, 0x601C, 0x73B2, 0x7469, 0x7F9A,  // U+F9A8
    0x8046, 0x9234, 0x96F6, 0x9748, 0x9818, 0x4F8B, 0x79AE, 0x91B4,  // U+F9B0
    0x96B8, 0x60E1, 0x4E86, 0x50DA, 0x5BEE, 0x5C3F, 0x6599, 0x6A02,  // U+F9B8
    0x71CE, 0x7642, 0x84FC, 0x907C, 0x9F8D, 0x6688, 0x962E, 0x5289,  // U+F9C0
    0x677B, 0x67F3, 0x6D41, 0x6E9C, 0x7409, 0x7559, 0x786B, 0x7D10,  // U+F9C8
    0x985E, 0x516D, 0x622E, 0x9678, 0x502B, 0x5D19, 0x6DEA, 0x8F2A,  // U+F9D0
    0x5F8B, 0x6144, 0x6817, 0x7387, 0x9686, 0x5229, 0x540F, 0x5C65,  // U+F9D8
    0x6613, 0x674E, 0x68A8, 0x6CE5, 0x7406, 0x75E2, 0x7F79, 0x88CF,  // U+F9E0
    0x88E1, 0x91CC, 0x96E2, 0x533F, 0x6EBA, 0x541D, 0x71D0, 0x7498,  // U+F9E8
    0x85FA, 0x96A3, 0x9C57, 0x9E9F, 0x6797, 0x6DCB, 0x81E8, 0x7ACB,  // U+F9F0
    0x7B20, 0x7C92, 0x72C0, 0x7099, 0x8B58, 0x4EC0, 0x8336, 0x523A,  // U+F9F8
    0x5207, 0x5EA6, 0x62D3, 0x7CD6, 0x5B85, 0x6D1E, 0x66B4, 0x8F3B,  // U+FA00
    0x884C, 0x964D, 0x898B, 0x5ED3, 0x5140, 0x55C0, 0x0000, 0x0000,  // U+FA08
    0x585A, 0x0000, 0x6674, 0x0000, 0x0000, 0x51DE, 0x732A, 0x76CA,  // U+FA10
    0x793C, 0x795E, 0x7965, 0x798F, 0x9756, 0x7CBE, 0x7FBD, 0x0000,  // U+FA18
    0x8612, 0x0000, 0x8AF8, 0x0000, 0x0000, 0x9038, 0x90FD, 0x0000,  // U+FA20
    0x0000, 0x0000, 0x98EF, 0x98FC, 0x9928, 0x9DB4, 0x90DE, 0x96B7,  // U+FA28
    0x4FAE, 0x50E7, 0x514D, 0x52C9, 0x52E4, 0x5351, 0x559D, 0x5606,  // U+FA30
    0x5668, 0x5840, 0x58A8, 0x5C64, 0x5C6E, 0x6094, 0x6168, 0x618E,  // U+FA38
    0x61F2, 0x654F, 0x65E2, 0x6691, 0x6885, 0x6D77, 0x6E1A, 0x6F22,  // U+FA40
    0x716E, 0x722B, 0x7422, 0x7891, 0x793E, 0x7949, 0x7948, 0x7950,  // U+FA48
    0x7956, 0x795D, 0x798D, 0x798E, 0x7A40, 0x7A81, 0x7BC0, 0x7DF4,  // U+FA50
    0x7E09, 0x7E41, 0x7F72, 0x8005, 0x81ED, 0x8279, 0x8279, 0x8457,  // U+FA58
    0x8910, 0x8996, 0x8B01, 0x8B39, 0x8CD3, 0x8D08, 0x8FB6, 0x9038,  // U+FA60
    0x96E3, 0x97FF, 0x983B, 0x6075, 0x0000, 0x8218, 0x0000, 0x0000,  // U+FA68
    0x4E26, 0x51B5, 0x5168, 0x4F80, 0x5145, 0x5180, 0x52C7, 0x52FA,  // U+FA70
    0x559D, 0x5555, 0x5599, 0x55E2, 0x585A, 0x58B3, 0x5944, 0x5954,  // U+FA78
    0x5A62, 0x5B28, 0x5ED2, 0x5ED9, 0x5F69, 0x5FAD, 0x60D8, 0x614E,  // U+FA80
    0x6108, 0x618E, 0x6160, 0x61F2, 0x6234, 0x63C4, 0x641C, 0x6452,  // U+FA88
    0x6556, 0x6674, 0x6717, 0x671B, 0x6756, 0x6B79, 0x6BBA, 0x6D41,  // U+FA90
    0x6EDB, 0x6ECB, 0x6F22, 0x701E, 0x716E, 0x77A7, 0x7235, 0x72AF,  // U+FA98
    0x732A, 0x7471, 0x7506, 0x753B, 0x761D, 0x761F, 0x76CA, 0x76DB,  // U+FAA0
    0x76F4, 0x774A, 0x7740, 0x78CC, 0x7AB1, 0x7BC0, 0x7C7B, 0x7D5B,  // U+FAA8
    0x7DF4, 0x7F3E, 0x8005, 0x8352, 0x83EF, 0x8779, 0x8941, 0x8986,  // U+FAB0
    0x8996, 0x8ABF, 0x8AF8, 0x8ACB, 0x8B01, 0x8AFE, 0x8AED, 0x8B39,  // U+FAB8
    0x8B8A, 0x8D08, 0x8F38, 0x9072, 0x9199, 0x9276, 0x967C, 0x96E3,  // U+FAC0
    0x9756, 0x97DB, 0x97FF, 0x980B, 0x983B, 0x9B12, 0x9F9C, 0x0000,  // U+FAC8
    0x0000, 0x0000, 0x3B9D, 0x4018, 0x4039, 0x0000, 0x0000, 0x0000,  // U+FAD0
    0x9F43, 0x9F8E, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,  // U+FAD8
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,  // U+FAE0
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,  // U+FAE8
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,  // U+FAF0
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,  // U+FAF8
};

// Unified form for a compatibility ideograph, 0 when there is no BMP one.
uint32_t unifiedIdeographFor(const uint32_t cp) {
  if (cp < 0xF900 || cp > 0xFAFF) return 0;
  return CJK_COMPAT_UNIFIED[cp - 0xF900];
}

// UTF-8 mark glyph for a text-emphasis style, nullptr for none. The sesame forms are the
// Vertical Forms codepoints; every mark here is inside the coverage the reading faces
// already carry for kutouten and enclosed CJK.
const char* emphasisMarkUtf8(const CssTextEmphasis e) {
  switch (e) {
    case CssTextEmphasis::FilledDot:
      return "\xE2\x80\xA2";  // •
    case CssTextEmphasis::OpenDot:
      return "\xE2\x97\xA6";  // ◦
    case CssTextEmphasis::FilledCircle:
      return "\xE2\x97\x8F";  // ●
    case CssTextEmphasis::OpenCircle:
      return "\xE2\x97\x8B";  // ○
    case CssTextEmphasis::FilledSesame:
      return "\xEF\xB9\x85";  // ﹅
    case CssTextEmphasis::OpenSesame:
      return "\xEF\xB9\x86";  // ﹆
    case CssTextEmphasis::FilledTriangle:
      return "\xE2\x96\xB2";  // ▲
    case CssTextEmphasis::OpenTriangle:
      return "\xE2\x96\xB3";  // △
    case CssTextEmphasis::FilledDoubleCircle:
      return "\xE2\x97\x89";  // ◉
    case CssTextEmphasis::OpenDoubleCircle:
      return "\xE2\x97\x8E";  // ◎
    default:
      return nullptr;
  }
}

std::string trimAndNormalize(const std::string& str) {
  if (str.empty()) return "";
  size_t start = 0;
  while (start < str.size() && isWhitespace(str[start])) {
    start++;
  }
  if (start == str.size()) return "";
  size_t end = str.size() - 1;
  while (end > start && isWhitespace(str[end])) {
    end--;
  }
  std::string result;
  result.reserve(end - start + 1);
  bool inSpace = false;
  for (size_t i = start; i <= end; i++) {
    if (isWhitespace(str[i])) {
      if (!inSpace) {
        result.push_back(' ');
        inSpace = true;
      }
    } else {
      result.push_back(str[i]);
      inSpace = false;
    }
  }
  return result;
}

bool matches(const char* tag_name, const char* const* possible_tags, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (strcmp(tag_name, possible_tags[i]) == 0) {
      return true;
    }
  }
  return false;
}

namespace {

// A prefix scan identifies paragraph-defined body fonts before any pages are laid out.
constexpr size_t BODY_FONT_SCAN_BYTES = 64 * 1024;

class BodyFontProbe {
  static constexpr size_t MAX_DEPTH = 16;
  static constexpr size_t MAX_FAMILIES = 33;  // 32 embedded faces plus the reader font
  struct Frame {
    uint32_t family = 0;
    uint32_t paragraphFamily = 0;
    CssTextAlign alignment = CssTextAlign::Justify;
    bool inBody = false;
    bool inParagraph = false;
    bool ignored = false;
  };
  struct Usage {
    uint32_t family = 0;
    uint32_t bytes = 0;
  };
  const CssParser& css;
  CssStyle resolvedStyle;
  std::array<CssAncestor, MAX_DEPTH> ancestors{};
  std::array<Frame, MAX_DEPTH> frames{};
  std::array<Usage, MAX_FAMILIES> usage{};
  size_t depth = 0;
  uint32_t rootFamily = 0;

  static void XMLCALL start(void* context, const XML_Char* name, const XML_Char** attrs) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    const size_t index = self.depth++;
    if (index >= MAX_DEPTH) return;
    std::string_view classes, id, inlineStyle;
    bool hidden = false;
    if (attrs) {
      for (size_t i = 0; attrs[i]; i += 2) {
        if (strcmp(attrs[i], "class") == 0) classes = attrs[i + 1];
        if (strcmp(attrs[i], "id") == 0) id = attrs[i + 1];
        if (strcmp(attrs[i], "style") == 0) inlineStyle = attrs[i + 1];
        if (strcmp(attrs[i], "hidden") == 0) hidden = true;
      }
    }
    auto& style = self.resolvedStyle;
    style = self.css.resolveStyle(name, classes, id, self.ancestors.data(), index);
    self.ancestors[index] = CssParser::makeAncestor(name, classes, id);
    if (!inlineStyle.empty()) style.applyOver(CssParser::parseInlineStyle(inlineStyle));
    auto& frame = self.frames[index];
    frame = index == 0 ? Frame{} : self.frames[index - 1];
    if (style.defined.fontFamily) frame.family = style.fontFamily;
    if (style.hasTextAlign()) frame.alignment = style.textAlign;
    if (strcmp(name, "html") == 0 || strcmp(name, "body") == 0) {
      if (style.defined.fontFamily) self.rootFamily = style.fontFamily;
    }
    if (strcmp(name, "body") == 0) frame.inBody = true;
    frame.ignored = frame.ignored || hidden || style.display == CssDisplay::None ||
                    VisibleTextUtils::isNonVisibleElement(name) || matches(name, HEADER_TAGS, std::size(HEADER_TAGS)) ||
                    strcmp(name, "blockquote") == 0 || strcmp(name, "table") == 0 || strcmp(name, "nav") == 0 ||
                    strcmp(name, "aside") == 0 || strcmp(name, "figure") == 0 || strcmp(name, "pre") == 0 ||
                    strcmp(name, "rt") == 0;
    if (strcmp(name, "p") == 0) {
      frame.inParagraph = true;
      frame.paragraphFamily = frame.family;
      frame.ignored =
          frame.ignored || frame.alignment == CssTextAlign::Center || frame.alignment == CssTextAlign::Right;
    }
  }

  static void XMLCALL end(void* context, const XML_Char*) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    if (self.depth > 0) --self.depth;
  }

  static void XMLCALL text(void* context, const XML_Char* text, const int length) {
    auto& self = *static_cast<BodyFontProbe*>(context);
    if (self.depth == 0 || self.depth > MAX_DEPTH) return;
    const auto& frame = self.frames[self.depth - 1];
    if (!frame.inBody || !frame.inParagraph || frame.ignored) return;
    uint32_t bytes = 0;
    for (int i = 0; i < length; ++i) {
      if (!isWhitespace(text[i])) ++bytes;
    }
    if (bytes == 0) return;
    for (auto& candidate : self.usage) {
      if (candidate.bytes == 0 || candidate.family == frame.paragraphFamily) {
        candidate.family = frame.paragraphFamily;
        candidate.bytes += bytes;
        return;
      }
    }
  }

  static void XMLCALL entity(void* context, const XML_Char* text, const int length) {
    if (length >= 3 && text[0] == '&' && text[length - 1] == ';') BodyFontProbe::text(context, "x", 1);
  }

 public:
  explicit BodyFontProbe(const CssParser& css) : css(css) {}

  void attach(XML_Parser parser) {
    XML_SetUserData(parser, this);
    XML_SetElementHandler(parser, start, end);
    XML_SetCharacterDataHandler(parser, text);
    XML_SetDefaultHandlerExpand(parser, entity);
  }

  uint32_t family() const {
    if (rootFamily != 0) return rootFamily;
    const auto best =
        std::max_element(usage.begin(), usage.end(), [](const Usage& a, const Usage& b) { return a.bytes < b.bytes; });
    return best->family;
  }
};

}  // namespace

const char* getAttribute(const XML_Char** atts, const char* attrName) {
  if (!atts) return nullptr;
  for (int i = 0; atts[i]; i += 2) {
    if (strcmp(atts[i], attrName) == 0) return atts[i + 1];
  }
  return nullptr;
}

uint16_t parseTableSpan(const char* value) {
  if (!value || value[0] == '\0') return 1;

  uint32_t span = 0;
  for (const char* current = value; *current != '\0'; ++current) {
    if (*current < '0' || *current > '9') return 1;
    const uint32_t digit = static_cast<uint32_t>(*current - '0');
    if (span > (UINT16_MAX - digit) / 10) return UINT16_MAX;
    span = span * 10 + digit;
  }
  return span == 0 ? UINT16_MAX : static_cast<uint16_t>(span);
}

// Returns true if IDs on this element are left out of the anchor map.
// A link to one is resolved on demand by Section::findUnindexedAnchor().
// Reading-system converters (Kobo KePub, Calibre, etc.) frequently inject thousands
// of such IDs for progress tracking or internal bookkeeping, and recording each one
// as a navigation anchor exhausts the heap on memory-constrained devices.
// Block-level, sectioning, and structural elements are always considered navigable.
bool isNonNavigableInlineElement(const char* name) { return strcmp(name, "span") == 0; }

bool isInternalEpubLink(const char* href) {
  if (!href || href[0] == '\0') return false;
  if (strncmp(href, "http://", 7) == 0 || strncmp(href, "https://", 8) == 0) return false;
  if (strncmp(href, "mailto:", 7) == 0) return false;
  if (strncmp(href, "ftp://", 6) == 0) return false;
  if (strncmp(href, "tel:", 4) == 0) return false;
  if (strncmp(href, "javascript:", 11) == 0) return false;
  return true;
}

bool isHeaderOrBlock(const char* name) {
  return matches(name, HEADER_TAGS, std::size(HEADER_TAGS)) || matches(name, BLOCK_TAGS, std::size(BLOCK_TAGS));
}

bool isTableStructuralTag(const char* name) {
  return strcmp(name, "table") == 0 || strcmp(name, "tr") == 0 || strcmp(name, "td") == 0 || strcmp(name, "th") == 0;
}

void ChapterHtmlSlimParser::applyDirectionToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasDirection()) {
    entry.hasDirection = true;
    entry.direction = css.direction;
  }
}

EpdFontFamily::Style ChapterHtmlSlimParser::fontStyleForTextDecoration(const CssTextDecoration decoration) {
  EpdFontFamily::Style style = EpdFontFamily::REGULAR;
  if ((decoration & CssTextDecoration::Underline) != CssTextDecoration::None) {
    style = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::UNDERLINE);
  }
  if ((decoration & CssTextDecoration::LineThrough) != CssTextDecoration::None) {
    style = static_cast<EpdFontFamily::Style>(style | EpdFontFamily::STRIKETHROUGH);
  }
  return style;
}

void ChapterHtmlSlimParser::applyTextEmphasisToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasTextEmphasis()) {
    entry.hasEmphasis = true;
    entry.emphasis = css.textEmphasis;
  }
}

void ChapterHtmlSlimParser::applyTextOrientationToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasTextOrientation()) {
    entry.hasOrientation = true;
    entry.orientation = css.textOrientation;
  }
}

void ChapterHtmlSlimParser::applyTextDecorationToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasTextDecoration()) {
    entry.hasTextDecoration = true;
    entry.textDecoration = css.textDecoration;
  }
}

void ChapterHtmlSlimParser::applyInlinePresentationToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (css.hasFontSize()) {
    entry.hasFontScale = true;
    entry.fontScaleRem = css.fontSize.unit == CssUnit::Rem;
    entry.fontScale = css.fontSize.value;
  }
  if (css.defined.whiteSpace) {
    entry.hasWhiteSpace = true;
    entry.preserveWhitespace = css.preserveWhitespace;
  }
  if (css.hasSmallCaps()) {
    entry.hasSmallCaps = true;
    entry.smallCaps = css.smallCaps;
  }
  if (css.hasTextTransform()) {
    entry.hasTextTransform = true;
    entry.textTransform = css.textTransform;
  }
  if (css.defined.fontFamily) {
    entry.hasFontFamily = true;
    entry.fontFamily = css.fontFamily;
  }
}

void ChapterHtmlSlimParser::applyVerticalAlignToEntry(StyleStackEntry& entry, const CssStyle& css) {
  if (!css.hasVerticalAlign()) return;
  if (css.verticalAlign == CssVerticalAlign::Super) {
    entry.hasSup = true;
    entry.sup = true;
  } else if (css.verticalAlign == CssVerticalAlign::Sub) {
    entry.hasSub = true;
    entry.sub = true;
  }
}

void ChapterHtmlSlimParser::pushBlockTextStyleEntry(const CssStyle& cssStyle) {
  const bool sized =
      cssStyle.hasFontSize() || std::any_of(inlineStyleStack.begin(), inlineStyleStack.end(),
                                            [](const StyleStackEntry& entry) { return entry.hasFontScale; });
  if (!cssStyle.hasFontWeight() && !cssStyle.hasFontStyle() && !cssStyle.hasTextDecoration() &&
      !cssStyle.hasSmallCaps() && !cssStyle.hasTextTransform() && !cssStyle.defined.whiteSpace &&
      !cssStyle.hasDirection() && !cssStyle.hasTextAlign() && !sized && !cssStyle.defined.fontFamily) {
    return;
  }

  StyleStackEntry entry;
  entry.depth = depth;
  if (cssStyle.hasFontWeight()) {
    entry.hasBold = true;
    entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
  }
  if (cssStyle.hasFontStyle()) {
    entry.hasItalic = true;
    entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
  }
  applyTextDecorationToEntry(entry, cssStyle);
  applyInlinePresentationToEntry(entry, cssStyle);
  if (sized) {
    // The block has already resolved its ancestors and its own declaration.
    entry.hasFontScale = true;
    entry.fontScaleRem = true;
    entry.fontScale = blockStyleStack.back().fontScale;
  }
  applyDirectionToEntry(entry, cssStyle);
  entry.setsParagraphDirection = true;
  if (cssStyle.hasTextAlign()) {
    entry.hasTextAlign = true;
    entry.textAlign = cssStyle.textAlign;
  }
  inlineStyleStack.push_back(entry);
  updateEffectiveInlineStyle();
}

void ChapterHtmlSlimParser::pushDecorationStyleEntry(const CssTextDecoration defaultDecoration,
                                                     const CssStyle& cssStyle) {
  StyleStackEntry entry;
  entry.depth = depth;
  entry.hasTextDecoration = true;
  entry.textDecoration = cssStyle.hasTextDecoration() ? cssStyle.textDecoration : defaultDecoration;
  if (cssStyle.hasFontWeight()) {
    entry.hasBold = true;
    entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
  }
  if (cssStyle.hasFontStyle()) {
    entry.hasItalic = true;
    entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
  }
  applyInlinePresentationToEntry(entry, cssStyle);
  applyDirectionToEntry(entry, cssStyle);
  applyTextEmphasisToEntry(entry, cssStyle);
  applyTextOrientationToEntry(entry, cssStyle);
  inlineStyleStack.push_back(entry);
  updateEffectiveInlineStyle();
}

// Update effective bold/italic/decorations based on block style and inline style stack
void ChapterHtmlSlimParser::updateEffectiveInlineStyle() {
  // Start with block-level styles
  effectiveBold = currentCssStyle.hasFontWeight() && currentCssStyle.fontWeight == CssFontWeight::Bold;
  effectiveItalic = currentCssStyle.hasFontStyle() && currentCssStyle.fontStyle == CssFontStyle::Italic;
  effectiveTextDecoration =
      currentCssStyle.hasTextDecoration() ? currentCssStyle.textDecoration : CssTextDecoration::None;
  effectiveSmallCaps = currentCssStyle.hasSmallCaps() && currentCssStyle.smallCaps;
  effectiveTextTransform = currentCssStyle.hasTextTransform() ? currentCssStyle.textTransform : CssTextTransform::None;
  effectivePreserveWhitespace = currentCssStyle.defined.whiteSpace && currentCssStyle.preserveWhitespace;
  bool paragraphDirectionDefined = false;
  bool paragraphIsRtl = false;
  if (!blockStyleStack.empty()) {
    const auto& blockStyle = blockStyleStack.back();
    paragraphDirectionDefined = blockStyle.directionDefined;
    paragraphIsRtl = blockStyle.isRtl;
  }
  effectiveDirectionDefined = paragraphDirectionDefined;
  effectiveDirection = paragraphIsRtl ? CssTextDirection::Rtl : CssTextDirection::Ltr;
  effectiveTextAlignDefined = currentCssStyle.hasTextAlign();
  effectiveTextAlign = currentCssStyle.textAlign;
  effectiveSup = false;
  effectiveSub = false;
  uint32_t fontFamily = 0;
  effectiveEmphasis = currentCssStyle.hasTextEmphasis() ? currentCssStyle.textEmphasis : CssTextEmphasis::None;
  effectiveOrientation =
      currentCssStyle.hasTextOrientation() ? currentCssStyle.textOrientation : CssTextOrientation::Mixed;

  // Apply inline style stack in order
  for (const auto& entry : inlineStyleStack) {
    if (entry.hasFontFamily) fontFamily = entry.fontFamily;
    if (entry.hasBold) {
      effectiveBold = entry.bold;
    }
    if (entry.hasItalic) {
      effectiveItalic = entry.italic;
    }
    // CSS line decorations propagate through descendants; child entries add
    // their own lines but cannot cancel an ancestor's already active line.
    if (entry.hasTextDecoration) {
      effectiveTextDecoration = effectiveTextDecoration | entry.textDecoration;
    }
    if (entry.hasWhiteSpace) effectivePreserveWhitespace = entry.preserveWhitespace;
    if (entry.hasSmallCaps) {
      effectiveSmallCaps = entry.smallCaps;
    }
    if (entry.hasTextTransform) effectiveTextTransform = entry.textTransform;
    if (entry.hasDirection) {
      effectiveDirectionDefined = true;
      effectiveDirection = entry.direction;
      if (entry.setsParagraphDirection) {
        paragraphDirectionDefined = true;
        paragraphIsRtl = entry.direction == CssTextDirection::Rtl;
      }
    }
    if (entry.hasTextAlign) {
      effectiveTextAlignDefined = true;
      effectiveTextAlign = entry.textAlign;
    }
    if (entry.hasSup) {
      effectiveSup = entry.sup;
      if (entry.sup) effectiveSub = false;
    }
    if (entry.hasSub) {
      effectiveSub = entry.sub;
      if (entry.sub) effectiveSup = false;
    }
    // Unlike line decorations, a descendant's "none" cancels an ancestor's mark.
    if (entry.hasEmphasis) {
      effectiveEmphasis = entry.emphasis;
    }
    if (entry.hasOrientation) {
      effectiveOrientation = entry.orientation;
    }
  }
  if (publisherFonts == PublisherFonts::Off ||
      (publisherFonts == PublisherFonts::Accents && fontFamily == bodyFontFamily)) {
    fontFamily = 0;
  }
  effectiveFontFamily = fontFamily;

  // Keep flow direction in the active empty text block. Inline direction remains
  // available for CSS inheritance without replacing the paragraph's base direction.
  if (currentTextBlock && currentTextBlock->isEmpty()) {
    auto& style = currentTextBlock->getBlockStyle();
    style.directionDefined = paragraphDirectionDefined;
    style.isRtl = paragraphIsRtl;
  }
}

void ChapterHtmlSlimParser::flushPendingAnchor() {
  if (stopRequested) return;
  if (pendingAnchorId.empty()) return;

  // If the pending anchor is a TOC chapter boundary, force a page break after the previous
  // block is flushed so the chapter starts on a fresh page.
  if (std::find(tocAnchors.begin(), tocAnchors.end(), pendingAnchorId) != tocAnchors.end()) {
    if (currentPage && !currentPage->elements.empty()) {
      completeCurrentPage();
      if (stopRequested) return;
    }
  }

  // Record deferred anchor after previous block is flushed (and any TOC page break)
  anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
  pendingAnchorId.clear();
}

void ChapterHtmlSlimParser::emitCurrentPage() {
  // Open boxes are sliced at the page break and continue on the next page.
  for (BoxScope& box : boxScopes) {
    emitBoxSegment(box, false);
    if (box.top >= 0) box.continued = true;
    box.top = box.bottom = -1;
  }
  completePageFn(std::move(currentPage), xpathParagraphIndex, xpathListItemIndex, currentPageVisibleOffset);
  recentLineCount = 0;
  keepWithNextLines = 0;
  paragraphLinesOnPage = 0;
}

void ChapterHtmlSlimParser::noteContent(const int top, const int bottom) {
  for (BoxScope& box : boxScopes) {
    if (box.top < 0) box.top = static_cast<int16_t>(top);
    box.bottom = static_cast<int16_t>(std::max<int>(box.bottom, bottom));
  }
}

// Glyphs of the page's last text line, which can reach below its spacing; 0 if no line ends the page.
// Non-text content placed after text starts at or below this, applied before its page-fit check.
int ChapterHtmlSlimParser::lastLineGlyphBottom() const {
  if (!currentPage || currentPage->elements.empty()) return 0;
  const PageElement& last = *currentPage->elements.back();
  if (last.getTag() != TAG_PageLine) return 0;
  const TextBlock& line = *static_cast<const PageLine&>(last).getBlock();
  const int lineFontId = line.blockFontId(fontId);
  return last.yPos + renderer.getLineHeight(lineFontId) + line.extraAscent(renderer, fontId) +
         line.getRubyShift(renderer.getFontAscenderSize(lineFontId));
}

void ChapterHtmlSlimParser::openBoxScope(BlockStyle& ownStyle, const CssStyle& cssStyle) {
  const bool shaded = cssStyle.defined.shaded && cssStyle.shaded;
  // Boxes are measured down the page; vertical columns run across it, so they get none.
  if (isVertical || tableDepth > 0 || boxScopes.size() >= MAX_BOX_SCOPES || (!cssStyle.hasVisibleBorder() && !shaded)) {
    return;
  }

  if (partWordBufferIndex > 0) flushPartWordBuffer();
  if (currentTextBlock && !currentTextBlock->isEmpty() && !listItemBulletOnly) {
    startNewTextBlock(blockStyleStack.back().withoutTop().withoutBottom());
  }

  BoxScope box;
  box.depth = depth;
  box.shaded = shaded;
  const CssBorderSide* sides[4] = {&cssStyle.borderTop, &cssStyle.borderRight, &cssStyle.borderBottom,
                                   &cssStyle.borderLeft};
  for (size_t i = 0; i < 4; ++i) {
    if (sides[i]->visible()) box.sides[i] = *sides[i];
  }
  const BlockStyle& parent = blockStyleStack.back();
  box.left = static_cast<int16_t>(parent.leftInset() + ownStyle.marginLeft);
  box.right = static_cast<int16_t>(viewportWidth - parent.rightInset() - ownStyle.marginRight);
  if (box.right - box.left < 8) return;

  // The border sits between margin and padding, so it joins the padding. Text also
  // keeps a small gap from the frame even when the book sets no padding.
  constexpr int16_t MIN_FRAME_GAP = 4;
  const auto pad = [&](int16_t& padding, const CssBorderSide& side) {
    if (side.width == 0 && !box.shaded) return;
    padding = static_cast<int16_t>(std::max(padding, MIN_FRAME_GAP) + side.width);
  };
  pad(ownStyle.paddingTop, box.sides[0]);
  pad(ownStyle.paddingRight, box.sides[1]);
  pad(ownStyle.paddingBottom, box.sides[2]);
  pad(ownStyle.paddingLeft, box.sides[3]);
  box.padTop = ownStyle.paddingTop;
  box.padBottom = ownStyle.paddingBottom;
  // The frame starts below the previous line's glyphs; the box's top margin can cover them.
  const int raise = lastLineGlyphBottom() - currentPageNextY - ownStyle.marginTop;
  if (raise > 0) currentPageNextY = static_cast<int16_t>(currentPageNextY + raise);
  boxScopes.push_back(box);
}

void ChapterHtmlSlimParser::closeBoxScope() {
  BoxScope box = boxScopes.back();
  boxScopes.pop_back();
  if (box.top < 0 && !box.continued) {
    // An element without content (a rule drawn with borders) gets its own height.
    // Its spacing still sits on the empty text block; consume it here instead.
    const int height = box.padTop + box.padBottom;
    if (height <= 0) return;
    int above = 0;
    int below = 0;
    if (currentTextBlock && currentTextBlock->isEmpty()) {
      BlockStyle& pending = currentTextBlock->getBlockStyle();
      above = pending.marginTop;
      below = pending.marginBottom;
      pending.marginTop = pending.paddingTop = pending.marginBottom = pending.paddingBottom = 0;
    }
    if (!currentPage) {
      currentPage.reset(new Page());
      currentPageNextY = 0;
      currentPageVisibleOffsetSet = false;
    }
    if (!currentPage->elements.empty() && currentPageNextY + above + height > viewportHeight) {
      completeCurrentPage();
      if (stopRequested) return;
      above = 0;
    }
    const int top = currentPageNextY + above;
    box.top = static_cast<int16_t>(top + box.padTop);
    box.bottom = box.top;
    currentPageNextY = static_cast<int16_t>(top + height + below);
    noteContent(top, top + height);
  }
  emitBoxSegment(box, true);
  // Glyphs can reach below tightly spaced lines; what follows starts below the frame.
  const int raise = std::min<int>(viewportHeight, box.bottom + box.padBottom) - currentPageNextY;
  if (box.top >= 0 && raise > 0) {
    currentPageNextY = static_cast<int16_t>(currentPageNextY + raise);
    // A block child leaves this padding pending on the next block; the frame used it.
    if (currentTextBlock && currentTextBlock->isEmpty()) {
      BlockStyle& pending = currentTextBlock->getBlockStyle();
      pending.paddingBottom = static_cast<int16_t>(pending.paddingBottom - std::min<int>(pending.paddingBottom, raise));
    }
  }
}

void ChapterHtmlSlimParser::emitBoxSegment(const BoxScope& box, const bool closing) {
  if (box.top < 0 || !currentPage) return;
  const int top = std::max(0, box.top - box.padTop);
  const int bottom = std::min<int>(viewportHeight, box.bottom + (closing ? box.padBottom : 0));
  if (bottom <= top) return;
  // A page break slices the box: the continuing edges are left open.
  const CssBorderSide sides[4] = {box.continued ? CssBorderSide{} : box.sides[0], box.sides[1],
                                  closing ? box.sides[2] : CssBorderSide{}, box.sides[3]};
  auto element =
      makeUniqueNoThrow<PageBorderBox>(static_cast<uint16_t>(box.right - box.left), static_cast<uint16_t>(bottom - top),
                                       sides, box.shaded, box.left, static_cast<int16_t>(top));
  if (!element) {
    LOG_ERR("EHP", "OOM: PageBorderBox");
    return;
  }
  currentPage->elements.push_back(std::move(element));
}

uint8_t ChapterHtmlSlimParser::dropCapLines(const CssStyle& style) {
  static_assert(MAX_DROP_CAP_BYTES == PageDropCap::MAX_TEXT_BYTES, "captured drop-cap text must fit a PageDropCap");
  if (style.defined.initialLetter && style.initialLetter > 0) {
    return style.initialLetter >= 2 ? style.initialLetter : 0;
  }
  const bool large = style.hasFontSize() && style.fontSize.value >= 1.5f;
  if (!large && !(style.defined.floatLeft && style.floatLeft)) return 0;
  // A floated letter without a size spans three lines; a sized one about its size in ems.
  return large ? static_cast<uint8_t>(std::clamp(static_cast<int>(style.fontSize.value + 0.5f), 2, 4)) : 3;
}

void ChapterHtmlSlimParser::applyFirstLineStyle(const char* tagName, const std::string& classAttr, const char* idAttr) {
  if (!cssParser || !cssParser->hasPseudoElementRules() || !currentTextBlock) return;
  const auto elementDepth = static_cast<size_t>(depth);
  const CssStyle firstLine =
      cssParser->resolveStyle(tagName, classAttr, idAttr, cssAncestors.data(),
                              elementDepth <= MAX_CSS_ANCESTORS ? elementDepth : 0, CssPseudo::FirstLine);
  // An explicit font-variant (normal included) overrides the one an open container set.
  if (firstLine.hasSmallCaps()) currentTextBlock->setFirstLineSmallCaps(firstLine.smallCaps);
}

void ChapterHtmlSlimParser::armFirstLetterDropCap(const char* tagName, const std::string& classAttr,
                                                  const char* idAttr) {
  // Drop caps are laid out in lines; vertical text has none (layoutVerticalColumns ignores them).
  if (isVertical || !cssParser || !cssParser->hasPseudoElementRules() || tableDepth > 0 || dropCap.length > 0) return;
  const auto elementDepth = static_cast<size_t>(depth);
  const CssStyle firstLetter =
      cssParser->resolveStyle(tagName, classAttr, idAttr, cssAncestors.data(),
                              elementDepth <= MAX_CSS_ANCESTORS ? elementDepth : 0, CssPseudo::FirstLetter);
  const uint8_t lines = dropCapLines(firstLetter);
  if (lines == 0) return;
  dropCap.firstLetterPending = true;
  dropCap.lines = lines;
  dropCap.bold = firstLetter.hasFontWeight() && firstLetter.fontWeight == CssFontWeight::Bold;
}

namespace {
// Opening quotes and other punctuation that lead into a drop cap letter.
bool isDropCapPunctuation(const uint32_t cp) {
  if (cp < 0x80) return std::ispunct(static_cast<int>(cp)) != 0;
  return cp == 0xA1 || cp == 0xAB || cp == 0xBB || cp == 0xBF || (cp >= 0x2010 && cp <= 0x205E) ||
         (cp >= 0x3008 && cp <= 0x3011);
}

bool endsCapitalizePending(const uint32_t cp) {
  return cp != ' ' && !isDropCapPunctuation(cp) && !utf8IsCombiningMark(cp);
}

void advanceCapitalizePending(const char* word, bool& capitalizePending) {
  const auto* in = reinterpret_cast<const unsigned char*>(word);
  uint32_t cp;
  while (capitalizePending && (cp = utf8NextCodepoint(&in))) {
    if (endsCapitalizePending(cp)) capitalizePending = false;
  }
}

// text-transform on a NUL-terminated word, in place; returns its new length.
// Every case pair mapped here is the same UTF-8 length or shorter, so the word
// never grows. capitalizePending is set at whitespace and block starts and
// carries across the pieces of one word: the first non-punctuation character
// ends it, so leading punctuation is skipped without deferring capitalization
// past unmapped letters.
int applyTextTransform(char* word, const CssTextTransform transform, bool& capitalizePending) {
  const auto* in = reinterpret_cast<const unsigned char*>(word);
  char* out = word;
  uint32_t cp;
  while ((cp = utf8NextCodepoint(&in))) {
    uint32_t mapped = cp;
    if (transform == CssTextTransform::Uppercase || (transform == CssTextTransform::Capitalize && capitalizePending)) {
      mapped = utf8SmallCapsUpper(cp);
    } else if (transform == CssTextTransform::Lowercase) {
      mapped = utf8ToLower(cp);
    }
    if (endsCapitalizePending(cp)) capitalizePending = false;
    // Writing never overtakes reading: mapped is no longer than cp.
    out = utf8AppendCodepoint(out, mapped);
  }
  *out = '\0';
  return static_cast<int>(out - word);
}
}  // namespace

// Returns false (and restores the captured text to the word buffer) once the
// capture is too long to be an initial letter, or reaches text that must be
// shaped: a drop cap draws codepoints one by one, which would split the cluster.
bool ChapterHtmlSlimParser::captureDropCapCodepoint(const char* bytes, const int length) {
  constexpr uint8_t MAX_DROP_CAP_CODEPOINTS = 3;
  const bool needsShaping =
      length >= 3 && ComplexShaper::startsComplexScript(reinterpret_cast<const unsigned char*>(bytes));
  if (needsShaping || dropCap.length + length > static_cast<int>(MAX_DROP_CAP_BYTES) ||
      dropCap.codepoints >= MAX_DROP_CAP_CODEPOINTS) {
    cancelDropCapToWord();
    return false;
  }
  char transformed[5];
  memcpy(transformed, bytes, static_cast<size_t>(length));
  transformed[length] = '\0';
  int transformedLength = length;
  if (effectiveTextTransform != CssTextTransform::None) {
    transformedLength = applyTextTransform(transformed, effectiveTextTransform, capitalizePending);
  } else if (capitalizePending) {
    advanceCapitalizePending(transformed, capitalizePending);
  }
  memcpy(dropCap.text + dropCap.length, transformed, static_cast<size_t>(transformedLength));
  dropCap.length = static_cast<uint8_t>(dropCap.length + transformedLength);
  dropCap.text[dropCap.length] = '\0';
  dropCap.codepoints++;
  if (dropCap.spanDepth < 0) {
    // ::first-letter takes leading punctuation plus the first letter.
    const auto* cursor = reinterpret_cast<const unsigned char*>(transformed);
    if (!isDropCapPunctuation(utf8NextCodepoint(&cursor))) dropCap.firstLetterPending = false;
  }
  return true;
}

void ChapterHtmlSlimParser::cancelDropCapToWord() {
  memcpy(partWordBuffer + partWordBufferIndex, dropCap.text, dropCap.length);
  partWordBufferIndex += dropCap.length;
  dropCap = DropCapState{};
}

void ChapterHtmlSlimParser::layoutCurrentBlock(const bool includeLastLine) {
  if (stopRequested) return;
  const int layoutFontId = prepareBlockFont(*currentTextBlock, currentBlockScale());
  const int horizontalInset = currentTextBlock->getBlockStyle().totalHorizontalInset();
  const uint16_t effectiveWidth =
      (horizontalInset < viewportWidth) ? static_cast<uint16_t>(viewportWidth - horizontalInset) : viewportWidth;
  bool topSpacingApplied = wordsExtractedInBlock != 0;
  const auto applyTopSpacing = [this, &topSpacingApplied]() {
    if (topSpacingApplied) return;
    const auto& style = currentTextBlock->getBlockStyle();
    if (style.marginTop > 0) currentPageNextY += style.marginTop;
    if (style.paddingTop > 0) currentPageNextY += style.paddingTop;
    topSpacingApplied = true;
  };
  const auto emitLine = [this, &applyTopSpacing](std::unique_ptr<TextBlock> textBlock, const uint32_t offset) {
    if (stopRequested) return;
    applyTopSpacing();
    addLineToPage(std::move(textBlock), offset);
  };
  layoutParagraph = currentTextBlock.get();
  if (dropCap.length > 0 && dropCap.spanDepth < 0 && !currentTextBlock->isEmpty()) {
    // Lines beside the letter must stay on its page.
    layoutParagraphHasDropCap = true;
    applyTopSpacing();
    layoutDropCapLines(layoutFontId, effectiveWidth, emitLine, includeLastLine);
  }
  currentTextBlock->layoutAndExtractLines(renderer, layoutFontId, effectiveWidth, emitLine, includeLastLine,
                                          characterSpacing, wordSpacingPercent, SIZE_MAX, &stopRequested);
  layoutParagraph = nullptr;
}

void ChapterHtmlSlimParser::layoutDropCapLines(
    const int layoutFontId, const uint16_t effectiveWidth,
    const std::function<void(std::unique_ptr<TextBlock>, uint32_t)>& emitLine, const bool includeLastLine) {
  const uint8_t lines = dropCap.lines;
  char text[MAX_DROP_CAP_BYTES + 1];
  memcpy(text, dropCap.text, sizeof(text));
  const EpdFontFamily::Style capStyle = dropCap.bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
  dropCap = DropCapState{};

  // Enlarging the family's largest installed size keeps outlines smoothest; an enlarged variant
  // would be scaled twice.
  int capFontId = 0;
  if (const uint32_t family = currentTextBlock->getBlockStyle().fontFamily; family != 0) {
    capFontId = renderer.resolveFontFamily(family, 3.0f);
  }
  if (capFontId == 0) capFontId = renderer.resolveInstalledFontVariant(fontId, 3.0f);
  if (capFontId == 0) capFontId = fontId;
  const int lineHeight = renderer.getLineHeight(layoutFontId, lineCompression);
  const int ascender = renderer.getFontAscenderSize(layoutFontId);
  int32_t advanceFP = 0;
  int bodyCapTop = 0;
  int sourceCapTop = 0;
  if (!renderer.getCodepointMetrics(layoutFontId, 'H', EpdFontFamily::REGULAR, advanceFP, bodyCapTop)) {
    bodyCapTop = ascender * 7 / 10;
  }
  if (!renderer.getCodepointMetrics(capFontId, 'H', capStyle, advanceFP, sourceCapTop) || sourceCapTop <= 0) {
    sourceCapTop = bodyCapTop > 0 ? bodyCapTop : 1;
  }
  // The letter's top aligns with the first line's capitals, its baseline with the last spanned line.
  const int capHeight = (lines - 1) * lineHeight + bodyCapTop;
  const int scale256 = std::clamp(capHeight * 256 / sourceCapTop, 256, 4096);

  int capWidth = renderer.getSpaceWidth(layoutFontId, EpdFontFamily::REGULAR);
  const auto* cursor = reinterpret_cast<const unsigned char*>(text);
  while (const uint32_t cp = utf8NextCodepoint(&cursor)) {
    int top = 0;
    if (renderer.getCodepointMetrics(capFontId, cp, capStyle, advanceFP, top)) {
      capWidth += fp4::toPixel(advanceFP * scale256 / 256);
    }
  }
  capWidth = std::min(capWidth, effectiveWidth / 2);

  // Keep every spanned line on the letter's page.
  const int contentHeight = lines * lineHeight + std::max(0, renderer.getLineHeight(layoutFontId) - lineHeight);
  if (!currentPage) {
    currentPage.reset(new Page());
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }
  if (!currentPage->elements.empty() && currentPageNextY + contentHeight > viewportHeight) {
    breakPageCarryingLines(keepWithNextCarry(), 0, visibleTextOffset);
    if (stopRequested) return;
  }
  BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
  const int top = currentPageNextY;
  auto element =
      makeUniqueNoThrow<PageDropCap>(capFontId, static_cast<uint16_t>(scale256), capStyle, text, blockStyle.leftInset(),
                                     static_cast<int16_t>(top + (lines - 1) * lineHeight + ascender));
  if (element) {
    currentPage->elements.push_back(std::move(element));
    noteContent(top, top + contentHeight);
  } else {
    LOG_ERR("EHP", "OOM: PageDropCap");
  }

  // The spanned lines wrap beside the letter; a drop-cap paragraph has no first-line indent.
  currentTextBlock->suppressFirstLineIndent();
  blockStyle.textIndent = 0;
  blockStyle.textIndentDefined = true;
  blockStyle.marginLeft = static_cast<int16_t>(blockStyle.marginLeft + capWidth);
  currentTextBlock->layoutAndExtractLines(renderer, layoutFontId, static_cast<uint16_t>(effectiveWidth - capWidth),
                                          emitLine, includeLastLine, characterSpacing, wordSpacingPercent, lines,
                                          &stopRequested);
  blockStyle.marginLeft = static_cast<int16_t>(blockStyle.marginLeft - capWidth);
  currentPageNextY = static_cast<int16_t>(std::max(static_cast<int>(currentPageNextY), top + lines * lineHeight));
}

void ChapterHtmlSlimParser::completeCurrentPage() {
  emitCurrentPage();
  completedPageCount++;
  if (stopRequested) return;
  currentPage.reset(new Page());
  currentPageNextY = 0;
  currentPageVisibleOffsetSet = false;
}

// Honors a pending page-break-after and the current block's page-break-before,
// once, before the block (or image) places its first content.
void ChapterHtmlSlimParser::applyPendingPageBreak() {
  bool requested = pendingPageBreak;
  pendingPageBreak = false;
  if (currentTextBlock) {
    BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
    requested = requested || blockStyle.pageBreakBefore;
    blockStyle.pageBreakBefore = false;
  }
  if (requested && currentPage && !currentPage->elements.empty()) {
    completeCurrentPage();
  }
}

void ChapterHtmlSlimParser::pushBlockStyle(const BlockStyle& accumulated) {
  // The break belongs to the element's first block only; blocks restarted from
  // the stack after a child closes must not break again.
  BlockStyle entry = accumulated;
  entry.pageBreakBefore = false;
  blockStyleStack.push_back(entry);
}

void ChapterHtmlSlimParser::setCurrentPageVisibleOffset(const uint32_t offset) {
  if (currentPageVisibleOffsetSet) return;
  // The first page always begins at the start of the body, even when the XHTML
  // contains leading formatting whitespace before its first rendered word.
  currentPageVisibleOffset = completedPageCount == 0 ? 0 : offset;
  currentPageVisibleOffsetSet = true;
}

// flush the contents of partWordBuffer to currentTextBlock
void ChapterHtmlSlimParser::flushPartWordBuffer() {
  // Block creation failed (OOM): drop the buffered text; parseStep() is about
  // to fail the build via layoutOom.
  if (!currentTextBlock) {
    partWordBufferIndex = 0;
    nextWordContinues = false;
    return;
  }

  if (effectivePreserveWhitespace) {
    currentTextBlock->suppressFirstLineIndent();
    auto& style = currentTextBlock->getBlockStyle();
    if (style.alignment == CssTextAlign::Justify) style.alignment = CssTextAlign::Left;
  }

  // Determine font style from depth-based tracking and CSS effective style
  const bool isBold = boldUntilDepth < depth || effectiveBold;
  const bool isItalic = italicUntilDepth < depth || effectiveItalic;

  // Combine style flags using bitwise OR
  EpdFontFamily::Style fontStyle = EpdFontFamily::REGULAR;
  if (isBold) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::BOLD);
  }
  if (isItalic) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::ITALIC);
  }
  fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | fontStyleForTextDecoration(effectiveTextDecoration));
  // Not in vertical text: there the bit is VERTICAL_FLIP.
  if (effectiveSmallCaps && !isVertical) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SMALL_CAPS);
  }
  if (effectiveSup) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUP);
  } else if (effectiveSub) {
    fontStyle = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::SUB);
  }

  // flush the buffer
  partWordBuffer[partWordBufferIndex] = '\0';
  if (effectiveTextTransform != CssTextTransform::None) {
    partWordBufferIndex = applyTextTransform(partWordBuffer, effectiveTextTransform, capitalizePending);
  } else if (capitalizePending) {
    advanceCapitalizePending(partWordBuffer, capitalizePending);
  }
  substituteMissingCompatibilityIdeographs();
  const size_t wordBytes = static_cast<size_t>(partWordBufferIndex);
  // Upstream's grid tables lay cells out in horizontal-model coordinates; a vertical page has
  // no place for that, so vertical books keep the stacked (flattened) table form.
  if (insideTableCell && !tableRowStacked && (isVertical || tableRowTextBytes + wordBytes > MAX_GRID_TABLE_ROW_BYTES)) {
    fallbackTableRowToStacked();
  }
  if (isVertical) {
    // Spend the pending whitespace run as a separator token.
    //
    // characterData drops HTML whitespace as a bare word boundary, which is right for horizontal
    // layout: that path re-inserts the gap at layout time via getSpaceAdvance() between words that
    // do not continue. Vertical layout has no such step — layoutVerticalColumns stacks each token by
    // its own advance and nothing else — so with no token to carry it the space simply vanished and
    // Latin phrases came out run together ("character length calculator" as one string).
    //
    // Emitting a token here rather than adding a rule to the vertical layout keeps the two writing
    // modes agreeing on where a space belongs, instead of giving vertical its own notion of it.
    //
    // Guarded on a non-empty buffer so an empty flush (an inline tag boundary, say) neither spends
    // the run nor emits a trailing separator, and on a non-empty block so a run that opens a
    // paragraph is discarded the way CSS collapsing discards it.
    if (partWordBufferIndex > 0) {
      if (pendingVerticalWhitespace && currentTextBlock && !currentTextBlock->isEmpty()) {
        currentTextBlock->addVerticalToken(" ", fontStyle, VerticalTextUtils::VerticalBehavior::Sideways,
                                           partWordVisibleOffset);
        currentTextBlock->setSizeSlotFrom(currentTextBlock->size() - 1, pendingVerticalWhitespaceSlot);
      }
      pendingVerticalWhitespace = false;
    }
    // Vertical layout tokenizes per codepoint: each glyph is its own cell, classified
    // (upright CJK / sideways Latin / tate-chu-yoko digits) so layoutVerticalColumns can
    // stack and orient it. Latin runs and 1-2 digit numbers are grouped into one token.
    // Per-token visible-offset tracking is not implemented for this path (see
    // addColumnToPage for the page-granularity fallback used instead).
    const size_t firstToken = currentTextBlock->size();
    const uint8_t sizeSlot = currentSizeSlot();
    flushPartWordBufferVertical(fontStyle);
    if (sizeSlot != 0) currentTextBlock->setSizeSlotFrom(firstToken, sizeSlot);
    if (insideFootnoteLink) {
      if (!currentTextBlock->linkTargetMatches(currentFootnoteLinkId, currentFootnote.href)) {
        currentFootnoteLinkId = currentTextBlock->addLinkTarget(currentFootnote.href);
      }
      currentTextBlock->setLinkIdFrom(firstToken, currentFootnoteLinkId);
    }
  } else {
    uint8_t linkId = 0;
    if (insideFootnoteLink) {
      if (!currentTextBlock->linkTargetMatches(currentFootnoteLinkId, currentFootnote.href)) {
        currentFootnoteLinkId = currentTextBlock->addLinkTarget(currentFootnote.href);
      }
      linkId = currentFootnoteLinkId;
    }
    const uint8_t sizeSlot = currentSizeSlot();
    const size_t wordIndex = currentTextBlock->size();
    currentTextBlock->addWord(partWordBuffer, fontStyle, false, nextWordContinues, partWordVisibleOffset, linkId,
                              sizeSlot, effectivePreserveWhitespace);
    applyHorizontalEmphasis(wordIndex);
    if (insideTableCell && !tableRowStacked) {
      tableRowTextBytes += wordBytes;
      size_t rowWords = currentTextBlock->size();
      for (const auto& cell : tableRowCells) rowWords += cell->size();
      if (rowWords > MAX_GRID_TABLE_ROW_WORDS) {
        fallbackTableRowToStacked();
      }
    }
  }
  partWordBufferIndex = 0;
  nextWordContinues = false;
  listItemBulletOnly = false;
}

// The open spans' combined font-size as a multiple of the body size; 0 when none sets one.
float ChapterHtmlSlimParser::currentInlineScale() const {
  float inlineScale = 0.0f;
  for (const auto& entry : inlineStyleStack) {
    if (!entry.hasFontScale) continue;
    const float base = inlineScale > 0.0f ? inlineScale : currentTextBlock->getBlockStyle().fontScale;
    inlineScale = entry.fontScaleRem ? entry.fontScale : base * entry.fontScale;
  }
  return inlineScale;
}

// The block's own size: a span wrapping all of its text counts as the block's font-size.
float ChapterHtmlSlimParser::currentBlockScale() const {
  return inlineSize.valid ? inlineSize.scale : currentTextBlock->getBlockStyle().fontScale;
}

// The size slot of the words being flushed, in either writing mode: 0 when they follow their
// block, a slot when an inline font-size or another family sets them apart from it.
uint8_t ChapterHtmlSlimParser::currentSizeSlot() {
  const float inlineScale = currentInlineScale();
  // Vertical text keeps the reader font: an embedded one may lack the vertical forms.
  const uint32_t family = isVertical ? 0 : effectiveFontFamily;
  // The paragraph's first word picks the block's family; words in another family get a slot.
  BlockStyle& blockStyle = currentTextBlock->getBlockStyle();
  if (currentTextBlock->isEmpty() || listItemBulletOnly) blockStyle.fontFamily = family;
  if (!(inlineScale > 0.0f && (inlineSize.valid || inlineScale != blockStyle.fontScale)) &&
      family == blockStyle.fontFamily) {
    return 0;
  }
  const float scale = inlineScale > 0.0f ? std::clamp(inlineScale, 0.5f, 3.0f) : currentBlockScale();
  return currentTextBlock->sizeSlotFor(scale, family);
}

// Attach bouten to a word the horizontal path just added, as a synthetic ruby annotation.
//
// The spacer is what makes the marks line up. Ruby draws in SUP style, which the renderer
// puts out at 50% scale, and one annotation is centred over the whole word, so bare marks
// advance only half a cell each and bunch into the middle of the run they mark. U+3000 is
// full-width, so at SUP it is the other half: mark + space is exactly one character cell,
// making the annotation as wide as the word and landing one mark per character.
//
// U+3000 shares its block with the brackets and kutouten on every page, so it is present
// in any face that can render the text being marked.
void ChapterHtmlSlimParser::applyHorizontalEmphasis(const size_t wordIndex) {
  const char* mark = resolveEmphasisMark(effectiveEmphasis);
  if (!mark) return;

  size_t codepoints = 0;
  for (int i = 0; i < partWordBufferIndex; i++) {
    if ((static_cast<unsigned char>(partWordBuffer[i]) & 0xC0) != 0x80) codepoints++;
  }
  // Long runs would build a string bigger than the word itself for no legibility gain.
  if (codepoints == 0 || codepoints > MAX_EMPHASIS_CODEPOINTS_PER_WORD) return;

  static constexpr char IDEOGRAPHIC_SPACE[] = "\xE3\x80\x80";  // U+3000
  constexpr size_t SPACE_LEN = sizeof(IDEOGRAPHIC_SPACE) - 1;
  const size_t markLen = strlen(mark);

  // addWord splits CJK text into one token per character, so the run this flush produced is
  // words[wordIndex .. size()). Each token gets as many marks as it has codepoints: one per kanji
  // or kana, several for a Latin or digit token that stayed whole. Hanging the whole run's marks
  // on the first token (the previous form) made that one character carry a ruby wider than the
  // line, and the horizontal ruby layout then spread its neighbours across the page to fit it
  // (seen 2026-09-06 on test_horizontal_ja.epub: 「は 一 文」 with thirteen marks above).
  const size_t tokenEnd = currentTextBlock->size();
  for (size_t t = wordIndex; t < tokenEnd; t++) {
    const std::string_view token = currentTextBlock->tokenAt(t);
    size_t tokenCodepoints = 0;
    for (const char c : token) {
      if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) tokenCodepoints++;
    }
    if (tokenCodepoints == 0) continue;
    std::string marks;
    marks.reserve((markLen + SPACE_LEN) * tokenCodepoints);
    for (size_t i = 0; i < tokenCodepoints; i++) {
      marks.append(mark, markLen);
      if (i + 1 < tokenCodepoints) marks.append(IDEOGRAPHIC_SPACE, SPACE_LEN);
    }
    currentTextBlock->setRubyForWordAt(t, marks);
  }
}

// Tokenize the pending buffer into vertical cells. Emits one token per CJK/upright
// codepoint; consecutive ASCII letters coalesce into a Sideways run and 1-2 digit
// numbers into a TateChuYoko token (3+ digits fall back to Sideways). A number keeps
// any separator standing between two of its digits, so 3.14 and 12:34 are one cell each
// and cannot be broken across a column.
void ChapterHtmlSlimParser::flushPartWordBufferVertical(const EpdFontFamily::Style fontStyle) {
  // Vertical layout emits roughly one token per codepoint, so a full buffer becomes a burst of
  // pushes. Reserve up front (worst case one token per byte) so the parallel arrays grow once.
  currentTextBlock->ensureTokenCapacity(static_cast<size_t>(partWordBufferIndex));

  // Bouten ride the ruby path, so they need the token range this flush produces.
  const char* emphasisMark = resolveEmphasisMark(effectiveEmphasis);
  const size_t emphasisFirstToken = emphasisMark ? currentTextBlock->size() : 0;
  // One mark per token. Vertical layout already gives every upright codepoint its own
  // cell, so a per-token annotation lands one mark beside one character with no spacing
  // trick needed; a coalesced Latin or tate-chu-yoko run takes a single mark over the
  // cell it occupies. The mark is 3 UTF-8 bytes, inside the small-string buffer, so this
  // costs no allocation per token.
  const auto applyEmphasis = [&]() {
    if (!emphasisMark) return;
    const size_t tokenEnd = currentTextBlock->size();
    for (size_t i = emphasisFirstToken; i < tokenEnd; i++) {
      currentTextBlock->setRubyForWordAt(i, emphasisMark);
    }
  };

  // CSS text-orientation / text-combine-upright on this run (the EBPAJ upright / sideways /
  // tcy classes). The classifier below decides per character; these decide for the span.
  if (effectiveOrientation != CssTextOrientation::Mixed && flushForcedOrientation(fontStyle, effectiveOrientation)) {
    applyEmphasis();
    return;
  }

  const auto* p = reinterpret_cast<const unsigned char*>(partWordBuffer);
  const auto* end = p + partWordBufferIndex;
  // Each token records the source offset of its first character, as the horizontal path
  // does per word, so a page can be found again after a relayout. Stepping through
  // sourceOffsetAfter skips the variation selectors characterData dropped from the buffer.
  uint32_t tokenOffset = partWordVisibleOffset;
  const auto takeOffset = [this, &tokenOffset](const uint32_t characters) {
    const uint32_t start = tokenOffset;
    tokenOffset = currentTextBlock->sourceOffsetAfter(start, characters);
    return start;
  };
  while (p < end) {
    const unsigned char* cpStart = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;

    if (VerticalTextUtils::isUprightInVertical(cp) || VerticalTextUtils::getVerticalPunctuationOffset(cp) != nullptr) {
      // Upright CJK/kana/punctuation: one cell each. 、。， become their Vertical
      // Forms counterparts when the reading face carries those glyphs, so the
      // draw path gets a real vertical glyph instead of the shifted horizontal one.
      const uint32_t formCp = VerticalTextUtils::verticalPresentationForm(cp);
      if (formCp != 0 && fontHasVerticalForm(formCp)) {
        std::string token;
        utf8AppendCodepoint(formCp, token);
        currentTextBlock->addVerticalToken(std::move(token), fontStyle, VerticalTextUtils::VerticalBehavior::Upright,
                                           takeOffset(1));
        continue;
      }
      currentTextBlock->addVerticalToken(std::string(reinterpret_cast<const char*>(cpStart), p - cpStart), fontStyle,
                                         VerticalTextUtils::VerticalBehavior::Upright, takeOffset(1));
      continue;
    }

    // Coalesce a run of ASCII digits or letters into a single sideways/tate-chu-yoko token.
    const bool isDigit = (cp >= '0' && cp <= '9');
    const unsigned char* runStart = cpStart;
    const unsigned char* runEnd = p;
    int runChars = 1;
    while (runEnd < end) {
      const unsigned char* peek = runEnd;
      const uint32_t next = utf8NextCodepoint(&peek);
      const bool nextDigit = (next >= '0' && next <= '9');
      const bool nextAscii = (next >= '!' && next <= '~');
      if (isDigit) {
        if (nextDigit) {
          runEnd = peek;
          runChars++;
          continue;
        }
        // A separator standing between two digits is part of the number, not a break in
        // it: 3.14, 12:34, 1,000, 3/4. Left out of the run, each of those became three
        // cells with a column break free to fall between them, and 3.14 duly came back
        // from the device split across two columns. The digit on the far side is what
        // makes it safe -- the full stop ending a sentence has no digit after it, so it
        // is not swallowed, and neither is the colon introducing a quotation.
        if (next == '.' || next == ',' || next == ':' || next == '/') {
          const unsigned char* after = peek;
          if (after < end) {
            const uint32_t following = utf8NextCodepoint(&after);
            if (following >= '0' && following <= '9') {
              runEnd = after;
              runChars += 2;
              continue;
            }
          }
        }
        break;
      }
      if (nextAscii && !nextDigit) {
        runEnd = peek;
        runChars++;
        continue;
      }
      break;
    }
    p = runEnd;
    std::string token(reinterpret_cast<const char*>(runStart), runEnd - runStart);
    // 1-2 digits and an exclamation/question pair share one upright cell; every other
    // ASCII run turns with the column.
    const bool tateChuYoko =
        (isDigit && runChars <= 2) || VerticalTextUtils::isTateChuYokoPunctuationPair(token.c_str());
    const auto behavior =
        tateChuYoko ? VerticalTextUtils::VerticalBehavior::TateChuYoko : VerticalTextUtils::VerticalBehavior::Sideways;

    // The run is ASCII: one codepoint per byte.
    const uint32_t runOffset = takeOffset(static_cast<uint32_t>(runChars));
    if (behavior == VerticalTextUtils::VerticalBehavior::Sideways) {
      addSidewaysToken(std::move(token), fontStyle, runOffset);
      continue;
    }

    currentTextBlock->addVerticalToken(std::move(token), fontStyle, behavior, runOffset);
  }

  applyEmphasis();
}

// A sideways run occupies its own WIDTH as the column's vertical extent, and the tokenizer
// coalesces every unbroken ASCII stretch into one token -- so a path or an identifier with
// no space in it ("package/metadata/manifest/spine/item/itemref") becomes a single token
// taller than the column. Column breaking works between tokens, so it cannot split that
// one, and the run is drawn straight through the status bar and off the panel. Break the
// run into column-sized pieces here, where the character boundaries are still known;
// layout then treats them as ordinary adjacent tokens. Only over-long runs are touched, so
// ordinary words are unchanged. The pieces are cut at byte boundaries, which for a Latin
// run is the same thing as character boundaries; a forced-sideways run of CJK text (see
// flushForcedOrientation) is cut at the character instead.
void ChapterHtmlSlimParser::addSidewaysToken(std::string token, const EpdFontFamily::Style fontStyle,
                                             uint32_t visibleOffset) {
  constexpr auto kSideways = VerticalTextUtils::VerticalBehavior::Sideways;
  // Measured in the font the run is laid out in: the size found for a CSS scale can be well off
  // it (no smaller file, or no room to load one). The nearest file to
  // a size of at most 3x is under 5x, so a run this short fits whatever is found: ordinary words
  // resolve nothing here.
  const int columnHeight = openBlockColumnHeight();
  // The paragraph's advances are only loaded once it is laid out: measured before that, every
  // character of every attempt below would be a card read of its own.
  const auto prepareAdvances = [&](const int font) {
    if (viewportHeight > 0 && renderer.isSdCardFont(font)) {
      renderer.ensureSdCardFontReady(font, token.c_str(),
                                     static_cast<uint8_t>(1u << (static_cast<uint8_t>(fontStyle) & 0x03)));
    }
  };
  prepareAdvances(fontId);
  int runFontId = fontId;
  if (viewportHeight > 0 && renderer.getTextAdvanceX(fontId, token.c_str(), fontStyle) * 6 > columnHeight) {
    // Ask for the slot, not the CSS size: once the slots run out the nearest one stands in.
    const uint8_t slot = currentSizeSlot();
    runFontId = fontIdForScale(slot != 0 ? currentTextBlock->sizeSlotScale(slot) : currentBlockScale());
    if (runFontId != fontId) prepareAdvances(runFontId);
  }
  if (viewportHeight <= 0 || renderer.getTextAdvanceX(runFontId, token.c_str(), fontStyle) <= columnHeight) {
    currentTextBlock->addVerticalToken(std::move(token), fontStyle, kSideways, visibleOffset);
    return;
  }
  const auto nextCharEnd = [&token](const size_t from) {
    size_t next = from + 1;
    while (next < token.size() && (static_cast<unsigned char>(token[next]) & 0xC0) == 0x80) next++;
    return next;
  };
  size_t pieceStart = 0;
  while (pieceStart < token.size()) {
    // Grow a piece one character at a time until the next one would overflow.
    size_t pieceEnd = pieceStart;
    size_t lastFitting = pieceStart;
    while (pieceEnd < token.size()) {
      const size_t next = nextCharEnd(pieceEnd);
      if (renderer.getTextAdvanceX(runFontId, token.substr(pieceStart, next - pieceStart).c_str(), fontStyle) >
          columnHeight) {
        break;
      }
      lastFitting = next;
      pieceEnd = next;
    }
    // A single character wider than the column would loop forever; emit it anyway.
    if (lastFitting == pieceStart) lastFitting = nextCharEnd(pieceStart);
    currentTextBlock->addVerticalToken(token.substr(pieceStart, lastFitting - pieceStart), fontStyle, kSideways,
                                       visibleOffset);
    uint32_t pieceChars = 0;
    for (size_t i = pieceStart; i < lastFitting; i++) {
      if ((static_cast<unsigned char>(token[i]) & 0xC0) != 0x80) pieceChars++;
    }
    visibleOffset = currentTextBlock->sourceOffsetAfter(visibleOffset, pieceChars);
    pieceStart = lastFitting;
  }
}

// The three non-default orientations, all of which the draw side reads back from the
// VERTICAL_FLIP style bit (TextBlock::renderVertical derives a token's setting from its
// text and the bit reverses that verdict), so nothing new travels through the page cache:
//
//   upright   every character in its own em cell, set upright. Characters that are upright
//             anyway go the usual way (vertical forms for 、。， included); a Latin letter,
//             a digit or an arrow gets a full cell and the flag, and is centred in it.
//   sideways  every character turned with the column. Characters that turn anyway are
//             coalesced into one run like ordinary Latin; an upright one (a fullwidth ！,
//             kana in a "横倒し" span) becomes a one-character sideways token with the flag.
//   combine   the whole run in one cell (tate-chu-yoko). Only for runs the tokenizer would
//             have turned: 1-2 digits and !? are set that way already, and anything
//             containing an upright character is prose the class was put on by mistake.
//             Wider than one and a half cells cannot be squeezed in and turns as usual.
bool ChapterHtmlSlimParser::flushForcedOrientation(const EpdFontFamily::Style fontStyle,
                                                   const CssTextOrientation orientation) {
  using VerticalTextUtils::VerticalBehavior;
  const auto flipped = static_cast<EpdFontFamily::Style>(fontStyle | EpdFontFamily::VERTICAL_FLIP);
  const auto* p = reinterpret_cast<const unsigned char*>(partWordBuffer);
  const auto* end = p + partWordBufferIndex;

  const auto isUprightByDefault = [](const uint32_t cp) {
    return VerticalTextUtils::isUprightInVertical(cp) || VerticalTextUtils::getVerticalPunctuationOffset(cp) != nullptr;
  };
  // What the draw-time classifier would set upright inside one cell on its own.
  const auto isNaturalTateChuYoko = [](const std::string& run) {
    if (VerticalTextUtils::isTateChuYokoPunctuationPair(run.c_str())) return true;
    if (run.empty() || run.size() > 2) return false;
    for (const char c : run) {
      if (c < '0' || c > '9') return false;
    }
    return true;
  };

  if (orientation == CssTextOrientation::Combine) {
    for (const unsigned char* q = p; q < end;) {
      const uint32_t cp = utf8NextCodepoint(&q);
      if (cp == 0) break;
      if (isUprightByDefault(cp)) return false;
    }
    std::string run(partWordBuffer, static_cast<size_t>(partWordBufferIndex));
    if (isNaturalTateChuYoko(run)) return false;
    const int cell = verticalCellWidthMemo > 0 ? verticalCellWidthMemo : renderer.getCjkCellWidth(fontId);
    if (renderer.getTextAdvanceX(fontId, run.c_str(), fontStyle) > cell * 3 / 2) return false;
    currentTextBlock->addVerticalToken(std::move(run), flipped, VerticalBehavior::TateChuYoko, partWordVisibleOffset);
    return true;
  }

  const bool upright = orientation == CssTextOrientation::Upright;
  std::string run;  // sideways: consecutive characters that turn anyway, kept as one token
  uint32_t runOffset = 0;
  uint32_t charOffset = partWordVisibleOffset;
  const auto flushRun = [&]() {
    if (run.empty()) return;
    // A lone digit pair or !? would be set upright by the draw-time classifier; flag it so
    // it turns with the rest of the span.
    const EpdFontFamily::Style style = isNaturalTateChuYoko(run) ? flipped : fontStyle;
    addSidewaysToken(std::move(run), style, runOffset);
    run.clear();
  };
  while (p < end) {
    const unsigned char* cpStart = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    const uint32_t offset = charOffset;
    charOffset = currentTextBlock->sourceOffsetAfter(charOffset, 1);
    const VerticalTextUtils::PunctuationOffset* punct = VerticalTextUtils::getVerticalPunctuationOffset(cp);
    const bool uprightByDefault = isUprightByDefault(cp);
    // Brackets and long marks are upright tokens that the draw side turns anyway.
    const bool turnsByDefault = punct != nullptr ? punct->rotate : !uprightByDefault;
    std::string token(reinterpret_cast<const char*>(cpStart), p - cpStart);
    if (upright) {
      if (uprightByDefault) {
        const uint32_t formCp = VerticalTextUtils::verticalPresentationForm(cp);
        if (formCp != 0 && fontHasVerticalForm(formCp)) {
          token.clear();
          utf8AppendCodepoint(formCp, token);
        }
        currentTextBlock->addVerticalToken(std::move(token), fontStyle, VerticalBehavior::Upright, offset);
      } else if (cp == ' ') {
        currentTextBlock->addVerticalToken(std::move(token), fontStyle, VerticalBehavior::Sideways, offset);
      } else {
        // A digit is already set upright in its cell by the draw side; the flag would turn it.
        const EpdFontFamily::Style style = isNaturalTateChuYoko(token) ? fontStyle : flipped;
        currentTextBlock->addVerticalToken(std::move(token), style, VerticalBehavior::TateChuYoko, offset);
      }
      continue;
    }
    if (turnsByDefault) {
      if (run.empty()) runOffset = offset;
      run += token;
      continue;
    }
    flushRun();
    currentTextBlock->addVerticalToken(std::move(token), flipped, VerticalBehavior::Sideways, offset);
  }
  flushRun();
  return true;
}

// Coverage-interval probe of the reading face, cached per form because the answer is
// needed once per 、。， in the chapter. Faces predating the Vertical Forms block
// answer false and the shifted-horizontal-glyph fallback stays in effect.
// Mark glyph for a text-emphasis style, substituting a dot when the reading face has no
// sesame. U+FE45/FE46 are the default shape for CSS text-emphasis and the usual choice in
// Japanese books, but they sit in Vertical Forms and most faces stop short of it -- the
// generated OST reading faces included. Drawing the replacement box for every marked
// character is worse than the dot every reader recognises as bouten, so the face is probed
// once and the shape downgraded if it comes back empty.
const char* ChapterHtmlSlimParser::resolveEmphasisMark(const CssTextEmphasis e) {
  const bool filledSesame = e == CssTextEmphasis::FilledSesame;
  if (!filledSesame && e != CssTextEmphasis::OpenSesame) {
    return emphasisMarkUtf8(e);
  }

  const uint8_t bit = filledSesame ? 1u : 2u;
  if ((sesameProbe & bit) == 0) {
    sesameProbe |= bit;
    const uint32_t cp = filledSesame ? 0xFE45 : 0xFE46;
    const auto& fonts = renderer.getFontMap();
    const auto it = fonts.find(fontId);
    if (it != fonts.end() && it->second.hasCodepoint(cp)) {
      sesameProbe |= static_cast<uint8_t>(bit << 2);
    }
  }
  if ((sesameProbe & static_cast<uint8_t>(bit << 2)) != 0) {
    return emphasisMarkUtf8(e);
  }
  return emphasisMarkUtf8(filledSesame ? CssTextEmphasis::FilledDot : CssTextEmphasis::OpenDot);
}

bool ChapterHtmlSlimParser::fontHasCodepoint(const uint32_t cp) const {
  const auto& fonts = renderer.getFontMap();
  const auto it = fonts.find(fontId);
  return it != fonts.end() && it->second.hasCodepoint(cp);
}

// Rewrite compatibility ideographs the reading face has no glyph for into their unified
// form. Both sit in the BMP and so encode to three UTF-8 bytes, which is what lets this
// patch the buffer in place instead of rebuilding it. Runs on the flush path so the
// vertical and horizontal tokenizers both see the substituted text.
void ChapterHtmlSlimParser::substituteMissingCompatibilityIdeographs() {
  auto* write = reinterpret_cast<unsigned char*>(partWordBuffer);
  const auto* p = write;
  const auto* end = p + partWordBufferIndex;
  while (p < end) {
    const unsigned char* cpStart = p;
    const uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (cp < 0xF900 || cp > 0xFAFF || (p - cpStart) != 3) continue;
    const uint32_t unified = unifiedIdeographFor(cp);
    if (unified == 0 || fontHasCodepoint(cp)) continue;
    auto* out = write + (cpStart - write);
    out[0] = static_cast<unsigned char>(0xE0 | (unified >> 12));
    out[1] = static_cast<unsigned char>(0x80 | ((unified >> 6) & 0x3F));
    out[2] = static_cast<unsigned char>(0x80 | (unified & 0x3F));
  }
}

bool ChapterHtmlSlimParser::fontHasVerticalForm(const uint32_t formCp) {
  const uint8_t bit = 1u << (formCp - 0xFE10);
  if ((vertFormProbe & bit) == 0) {
    vertFormProbe |= bit;
    const auto& fonts = renderer.getFontMap();
    const auto it = fonts.find(fontId);
    if (it != fonts.end() && it->second.hasCodepoint(formCp)) {
      vertFormProbe |= bit << 4;
    }
  }
  return (vertFormProbe & (bit << 4)) != 0;
}

void ChapterHtmlSlimParser::breakTextLine(const BlockStyle& style) {
  const bool hasText = currentTextBlock && !currentTextBlock->isEmpty();
  if (!hasText && currentPage && !currentPage->elements.empty()) {
    const int lineHeight = renderer.getLineHeight(fontId, lineCompression);
    currentPageNextY = static_cast<int16_t>(std::min<int>(viewportHeight, currentPageNextY + lineHeight));
  }
  startNewTextBlock(style, false);
  if (currentTextBlock && (hasText || effectivePreserveWhitespace)) currentTextBlock->suppressFirstLineIndent();
}

// start a new text block if needed
void ChapterHtmlSlimParser::startNewTextBlock(const BlockStyle& blockStyle, const bool paragraphEnd) {
  if (stopRequested) return;
  nextWordContinues = false;          // New block = new paragraph, no continuation
  pendingVerticalWhitespace = false;  // and no separator carried across the paragraph boundary
  capitalizePending = true;
  if (currentTextBlock) {
    // already have a text block running and it is empty - just reuse it
    if (currentTextBlock->isEmpty()) {
      if (paragraphEnd) currentTextBlock->resetFirstLineIndent();
      // The reused block may have been created on the other side of a heading boundary.
      currentTextBlock->setHyphenationEnabled(blockHyphenationEnabled());
      // The stack accumulates horizontal margins and text properties from ancestors.
      // Vertical margins are per-element and not inherited through the stack, but
      // container elements deposit their vertical margins on the empty block when they
      // open. Merge those into the new style so the first child in a container inherits
      // the container's vertical spacing.
      const auto style = currentTextBlock->getBlockStyle();
      auto merged = style.getCombinedBlockStyle(blockStyle, BlockStyle::CombineAxis::Vertical);
      if (isVertical) {
        // In vertical text the stack already hands every descendant the container's padding
        // (inheritColumnInsets), so the deposit on the empty block is the same padding again.
        // The vertical merge sums padding, which put the first child of a padding-top:2em box
        // 4em down while its siblings sat at 2em (test 25, 2026-09-26). Take the larger instead,
        // as the merge already does for margins.
        merged.paddingTop = std::max(style.paddingTop, blockStyle.paddingTop);
      }
      currentTextBlock->setBlockStyle(merged);
      inlineSize = InlineSizeState{};

      flushPendingAnchor();
      return;
    }

    // <li> added a bullet as the first word, making the block non-empty. When a nested
    // block-level child (<p>, <div>, etc.) opens, reuse the block instead of flushing
    // the bullet to its own line. The bullet stays inline with the child's text.
    if (listItemBulletOnly) {
      const auto style = currentTextBlock->getBlockStyle();
      currentTextBlock->setBlockStyle(style.getCombinedBlockStyle(blockStyle, BlockStyle::CombineAxis::Vertical));
      listItemBulletOnly = false;
      flushPendingAnchor();
      return;
    }

    makePages(true, paragraphEnd);
    if (stopRequested) return;
  }
  // If the pending anchor is a TOC chapter boundary, force a page break after the previous
  // block is flushed so the chapter starts on a fresh page.
  flushPendingAnchor();
  if (stopRequested) return;
  dropCap.firstLetterPending = false;
  inlineSize = InlineSizeState{};
  currentTextBlock = makeUniqueNoThrow<ParsedText>(blockHyphenationEnabled(), focusReadingEnabled, blockStyle,
                                                   paragraphIndentSpaces, isVertical);
  if (!currentTextBlock) {
    // Evict rebuildable caches and retry once before failing the build.
    freeink::MemoryManager::instance().ensureFree(4 * 1024);
    currentTextBlock = makeUniqueNoThrow<ParsedText>(blockHyphenationEnabled(), focusReadingEnabled, blockStyle,
                                                     paragraphIndentSpaces, isVertical);
  }
  if (!currentTextBlock) {
    LOG_ERR("EHP", "OOM: ParsedText");
    layoutOom = true;  // parseStep() turns this into ParseStatus::Error
  }
  wordsExtractedInBlock = 0;
  listItemBulletOnly = false;
}

void ChapterHtmlSlimParser::emitHorizontalRule(const BlockStyle& blockStyle) {
  if (stopRequested) return;
  if (partWordBufferIndex > 0) {
    flushPartWordBuffer();
  }

  if (currentTextBlock) {
    const BlockStyle parentBlockStyle = currentTextBlock->getBlockStyle();
    startNewTextBlock(parentBlockStyle);
  }

  if (isVertical) {
    // Vertical pages fill by column (currentPageNextX) and never advance currentPageNextY, so a
    // horizontal rule would be drawn across the column heads. The break is kept as one blank
    // column, the usual form of a scene break in vertical text. At the start of a page it adds
    // nothing, and a cursor already past the left edge makes the next column start a new page.
    if (currentPage && !currentPage->elements.empty() && verticalCursorPageIndex == completedPageCount) {
      currentPageNextX = static_cast<int16_t>(currentPageNextX - verticalColumnWidth() - verticalColumnSpacing());
    }
    return;
  }

  if (!currentPage) {
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      LOG_ERR("EHP", "Failed to create page for horizontal rule");
      return;
    }
    currentPageNextY = 0;
  }

  const int16_t lineHeight = static_cast<int16_t>(renderer.getLineHeight(fontId, lineCompression));
  const int16_t defaultVerticalSpacing = static_cast<int16_t>(lineHeight / 2);
  const int16_t topSpacing =
      static_cast<int16_t>((blockStyle.marginTop > 0 ? blockStyle.marginTop : defaultVerticalSpacing) +
                           (blockStyle.paddingTop > 0 ? blockStyle.paddingTop : 0));
  const int16_t bottomSpacing =
      static_cast<int16_t>((blockStyle.marginBottom > 0 ? blockStyle.marginBottom : defaultVerticalSpacing) +
                           (blockStyle.paddingBottom > 0 ? blockStyle.paddingBottom : 0));
  constexpr uint8_t ruleThickness = 2;
  const int16_t availableWidth =
      std::max<int16_t>(1, static_cast<int16_t>(viewportWidth - blockStyle.totalHorizontalInset()));
  const int16_t width = std::max<int16_t>(1, static_cast<int16_t>(availableWidth / 4));
  const int16_t xPos = static_cast<int16_t>(blockStyle.leftInset() + ((availableWidth - width) / 2));
  const int clearTopSpacing = std::max<int>(topSpacing, lastLineGlyphBottom() - currentPageNextY);
  const int16_t totalHeight = static_cast<int16_t>(clearTopSpacing + ruleThickness + bottomSpacing);

  if (!currentPage->elements.empty() && currentPageNextY + totalHeight > viewportHeight) {
    setCurrentPageVisibleOffset(visibleTextOffset);
    emitCurrentPage();
    completedPageCount++;
    if (stopRequested) return;
    currentPage.reset(new (std::nothrow) Page());
    if (!currentPage) {
      LOG_ERR("EHP", "Failed to create page after horizontal-rule page break");
      return;
    }
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }

  // The rule starts below the previous line's glyphs; its top spacing can cover them.
  currentPageNextY += std::max<int>(topSpacing, lastLineGlyphBottom() - currentPageNextY);

  auto pageRule = makeUniqueNoThrow<PageHorizontalRule>(width, ruleThickness, xPos, currentPageNextY);
  if (!pageRule) {
    LOG_ERR("EHP", "Failed to create PageHorizontalRule");
    return;
  }
  currentPage->elements.push_back(std::move(pageRule));
  setCurrentPageVisibleOffset(visibleTextOffset);
  noteContent(currentPageNextY, currentPageNextY + ruleThickness);
  keepWithNextLines = 0;
  currentPageNextY = static_cast<int16_t>(currentPageNextY + ruleThickness + bottomSpacing);

  if (!pendingAnchorId.empty()) {
    anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
    pendingAnchorId.clear();
  }
}

void ChapterHtmlSlimParser::fallbackTableRowToStacked() {
  if (tableRowStacked) {
    return;
  }

  auto activeCell = std::move(currentTextBlock);
  tableRowStacked = true;

  for (auto& cell : tableRowCells) {
    currentTextBlock = std::move(cell);
    wordsExtractedInBlock = 0;
    if (currentTextBlock && !currentTextBlock->isEmpty()) {
      makePages();
    }
  }
  tableRowCells.clear();
  currentTextBlock = std::move(activeCell);
  wordsExtractedInBlock = 0;
}

void ChapterHtmlSlimParser::closeTableCell() {
  if (!insideTableCell) {
    return;
  }
  insideTableCell = false;
  const int bottomPadding = blockStyleStack.back().paddingBottom;
  blockStyleStack.pop_back();

  if (!currentTextBlock) {
    return;
  }

  // Latch before the cell leaves currentTextBlock: parseStep()'s dropped-word
  // check only inspects currentTextBlock, so a cell parsed and moved (or reset
  // while empty) within one XML buffer would otherwise lose its OOM flag.
  if (currentTextBlock->hadDroppedWords()) {
    layoutOom = true;
  }

  if (!tableRowStacked && tableRowCells.size() >= MAX_GRID_TABLE_COLUMNS) {
    fallbackTableRowToStacked();
  }

  if (tableRowStacked) {
    wordsExtractedInBlock = 0;
    if (!currentTextBlock->isEmpty()) {
      makePages();
    } else {
      currentPageNextY += bottomPadding;
    }
    currentTextBlock.reset();
    return;
  }

  tableRowCells.push_back(std::move(currentTextBlock));
}

void ChapterHtmlSlimParser::addTableRowSeparator() {
  // Vertical pages never advance currentPageNextY: every separator would land as a full-width
  // line across the column heads. The stacked rows read as separate paragraphs without it.
  if (isVertical) return;
  // The rule starts below the row's last glyphs.
  const int top = std::max<int>(currentPageNextY, lastLineGlyphBottom());
  if (!currentPage || currentPage->elements.empty() || viewportWidth == 0 ||
      top + TABLE_ROW_SEPARATOR_GAP > viewportHeight) {
    return;
  }

  auto separator = makeUniqueNoThrow<PageHorizontalRule>(viewportWidth, TABLE_ROW_SEPARATOR_THICKNESS, 0, top + 1);
  if (!separator) {
    LOG_ERR("EHP", "OOM: table row separator");
    return;
  }
  if (currentPage->elements.capacity() == currentPage->elements.size()) {
    currentPage->elements.reserve(currentPage->elements.size() + 1);
  }
  currentPage->elements.push_back(std::move(separator));
  currentPageNextY = static_cast<int16_t>(top + TABLE_ROW_SEPARATOR_GAP);
}

namespace {
// Text of an entity such as &amp; or &#x3042;, or "n" when it is unknown: about one character wide.
std::string tableEntityText(const char* markup, const size_t length) {
  const std::string_view entity(markup, length);
  if (entity.size() > 3 && entity[1] == '#') {
    const bool hex = entity[2] == 'x' || entity[2] == 'X';
    const unsigned long cp = strtoul(markup + (hex ? 3 : 2), nullptr, hex ? 16 : 10);
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return "n";
    std::string text;
    utf8AppendCodepoint(static_cast<uint32_t>(cp), text);
    return text;
  }
  const char* value = lookupHtmlEntity(markup, length);
  return value ? value : "n";
}
}  // namespace

// Author padding on one side of a cell, bounded so even a stacked cell leaves room for content.
int16_t ChapterHtmlSlimParser::tableCellSidePadding(const bool defined, const CssLength& length) const {
  if (!defined) return TABLE_CELL_HORIZONTAL_PADDING;
  const float emSize = static_cast<float>(renderer.getFontAscenderSize(fontId));
  return static_cast<int16_t>(std::clamp<int>(length.toPixelsInt16(emSize, viewportWidth), 0, viewportWidth / 4));
}

// Streams a table's raw markup from its opening tag and measures each column's
// longest word and longest unwrapped line, so every row can share one set of
// widths. Returns false when the table is too long or too wide to plan.
bool ChapterHtmlSlimParser::measureTableColumns(HalFile& file, TableColumnMeasure& out) {
  out = TableColumnMeasure{};
  constexpr size_t MAX_SCAN_BYTES = 32 * 1024;
  const bool sdFont = renderer.isSdCardFont(fontId);
  const int spaceWidth = renderer.getSpaceWidth(fontId, EpdFontFamily::REGULAR);

  char buffer[96];
  char word[40];
  size_t wordLength = 0;
  int unitWidth = 0;        // unbreakable run so far: a word, or a CJK character with its attached punctuation
  uint32_t previousCp = 0;  // last codepoint of the current word
  bool spacePending = false;
  char tagText[160];
  size_t tagLength = 0;
  char lastTagChar = 0;
  bool inTag = false;
  char entity[16];
  size_t entityLength = 0;  // nonzero inside an entity
  char quote = 0;
  int tableNesting = 0;
  int column = -1;
  bool inCell = false;
  bool skipCell = false;
  bool inRowGroup = false;  // inside thead, tbody or tfoot
  size_t lastCellTag = 0;   // hash of the cell tag cellPadding and cellState were resolved for
  uint16_t cellPadding = TABLE_CELL_HORIZONTAL_PADDING * 2;
  struct TextState {
    float scale = 1.0f;
    bool bold = false;
    bool italic = false;
  };
  constexpr size_t MAX_INLINE_LEVELS = 8;
  TextState tableState;
  {
    BlockStyle inherited;
    applyBlockFontScale(inherited, CssStyle{}, "td");
    tableState = {inherited.fontScale, effectiveBold, effectiveItalic};
  }
  TextState groupState = tableState;
  TextState rowState = tableState;
  TextState cellState = tableState;
  TextState inlineStates[MAX_INLINE_LEVELS];  // open inline elements of the cell
  size_t inlineLevel = 0;                     // may exceed the array: deeper elements keep the style
  int textFontId = fontId;
  int lineWidth = 0;
  EpdFontFamily::Style style = EpdFontFamily::REGULAR;

  const auto finishUnit = [&] {
    if (unitWidth == 0 || column < 0) return;
    out.minWidth[column] = static_cast<uint16_t>(std::clamp<int>(unitWidth, out.minWidth[column], UINT16_MAX));
    lineWidth += (spacePending ? spaceWidth : 0) + unitWidth;
    spacePending = false;
    unitWidth = 0;
  };
  // Splits where the line layout may break CJK text, so a sentence without spaces does not
  // count as one long word.
  const auto flushChunk = [&] {
    if (wordLength == 0) return;
    word[wordLength] = '\0';
    // Focus Reading sets the head of a word bold. Measure all of it bold, which is never narrower.
    const auto wordStyle = focusReadingEnabled ? static_cast<EpdFontFamily::Style>(style | EpdFontFamily::BOLD) : style;
    if (sdFont) {
      renderer.ensureSdCardFontReady(textFontId, word, static_cast<uint8_t>((1u << style) | (1u << wordStyle)));
    }
    const auto measureUnit = [&](const char* text) {
      const auto* first = reinterpret_cast<const uint8_t*>(text);
      const auto unitStyle = utf8IsCjkBreakable(utf8NextCodepoint(&first)) ? style : wordStyle;
      return renderer.getTextAdvanceX(textFontId, text, unitStyle, characterSpacing);
    };
    const auto* cursor = reinterpret_cast<const uint8_t*>(word);
    char* unitStart = word;
    while (*cursor) {
      char* const at = word + (cursor - reinterpret_cast<const uint8_t*>(word));
      const uint32_t cp = utf8NextCodepoint(&cursor);
      if (previousCp != 0 && (utf8IsCjkBreakable(previousCp) || utf8IsCjkBreakable(cp)) &&
          CjkBreaks::hasBreakOpportunityBetween(previousCp, cp)) {
        const char kept = *at;
        *at = '\0';
        unitWidth += measureUnit(unitStart);
        *at = kept;
        finishUnit();
        lineWidth += characterSpacing;
        out.breaksCjk[column] = true;
        out.cjkCell[column] =
            std::max<uint16_t>(out.cjkCell[column], static_cast<uint16_t>(renderer.getCjkCellWidth(textFontId)));
        unitStart = at;
      } else if (at == word && previousCp != 0) {
        unitWidth += characterSpacing;  // the word goes on from the previous chunk
      }
      previousCp = cp;
    }
    unitWidth += measureUnit(unitStart);
    wordLength = 0;
  };
  const auto finishWord = [&] {
    flushChunk();
    finishUnit();
    previousCp = 0;
    spacePending = lineWidth > 0;
  };
  const auto finishLine = [&] {
    finishWord();
    if (column >= 0) {
      out.prefWidth[column] =
          static_cast<uint16_t>(std::max<int>(out.prefWidth[column], std::min<int>(lineWidth, UINT16_MAX)));
    }
    lineWidth = 0;
    spacePending = false;
  };
  const auto attribute = [&](const std::string_view key) -> std::string_view {
    const std::string_view text(tagText, tagLength);
    size_t at = 0;
    while (at < text.size() && !isWhitespace(text[at])) ++at;  // element name
    while (at < text.size()) {
      while (at < text.size() && isWhitespace(text[at])) ++at;
      const size_t nameStart = at;
      while (at < text.size() && !isWhitespace(text[at]) && text[at] != '=') ++at;
      const std::string_view name = text.substr(nameStart, at - nameStart);
      while (at < text.size() && (isWhitespace(text[at]) || text[at] == '=')) ++at;
      if (at >= text.size() || (text[at] != '"' && text[at] != '\'')) return {};
      const size_t end = text.find(text[at], at + 1);
      if (end == std::string_view::npos) return {};
      if (name == key) return text.substr(at + 1, end - at - 1);
      at = end + 1;
    }
    return {};
  };
  // Style of the element in tagText, whose parent is `level` levels below the table. Its ancestor
  // slot has not been parsed yet and is rewritten when it is.
  const auto resolveTag = [&](const std::string_view tag, const size_t level) -> CssStyle {
    if (!cssParser) return {};
    const size_t index = static_cast<size_t>(depth) + 1 + level;
    CssStyle css = cssParser->resolveStyle(tag, attribute("class"), attribute("id"), cssAncestors.data(),
                                           index <= MAX_CSS_ANCESTORS ? index : 0);
    if (index < MAX_CSS_ANCESTORS) {
      cssAncestors[index] = CssParser::makeAncestor(tag, attribute("class"), attribute("id"));
    }
    const std::string_view inlineStyle = attribute("style");
    if (!inlineStyle.empty()) css.applyOver(CssParser::parseInlineStyle(inlineStyle));
    return css;
  };
  const auto applyWeightAndSlant = [](TextState& state, const CssStyle& css) {
    if (css.hasFontWeight() && css.fontWeight != CssFontWeight::Inherit) {
      state.bold = css.fontWeight == CssFontWeight::Bold;
    }
    if (css.hasFontStyle() && css.fontStyle != CssFontStyle::Inherit) {
      state.italic = css.fontStyle == CssFontStyle::Italic;
    }
  };
  const auto applySize = [](TextState& state, const CssStyle& css) {
    if (!css.hasFontSize()) return;
    state.scale = css.fontSize.unit == CssUnit::Rem ? css.fontSize.value : state.scale * css.fontSize.value;
  };
  const auto useState = [&](const TextState& state) {
    style = static_cast<EpdFontFamily::Style>((state.bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR) |
                                              (state.italic ? EpdFontFamily::ITALIC : EpdFontFamily::REGULAR));
    textFontId = fontIdForScale(std::clamp(state.scale, 0.5f, 3.0f));
  };
  const auto resolveCell = [&](const std::string_view tag) {
    const size_t hash = std::hash<std::string_view>{}(std::string_view(tagText, tagLength));
    if (hash == lastCellTag) return;
    // A tag cut at the end of the buffer may share its start with another one.
    lastCellTag = tagLength + 1 < sizeof(tagText) ? hash : 0;
    const CssStyle css = resolveTag(tag, inRowGroup ? 2 : 1);
    cellState = rowState;
    if (tag == "th") cellState.bold = true;
    applyWeightAndSlant(cellState, css);
    applySize(cellState, css);
    cellState.scale = std::clamp(cellState.scale, 0.5f, 3.0f);  // as in applyBlockFontScale()
    cellPadding = static_cast<uint16_t>(tableCellSidePadding(css.hasPaddingLeft(), css.paddingLeft) +
                                        tableCellSidePadding(css.hasPaddingRight(), css.paddingRight));
  };
  // Returns 1 when the table ends, -1 when it cannot be planned, 0 otherwise.
  const auto handleTag = [&]() -> int {
    tagText[tagLength] = '\0';
    const bool closing = tagText[0] == '/';
    const bool selfClosing = lastTagChar == '/' && !closing;
    const char* name = tagText + (closing ? 1 : 0);
    size_t nameLength = 0;
    while (name[nameLength] && !isWhitespace(name[nameLength]) && name[nameLength] != '/') ++nameLength;
    const std::string_view tag(name, nameLength);
    if (tag == "table") {
      tableNesting += closing ? -1 : 1;
      if (tableNesting == 0) return 1;
      return 0;
    }
    if (tableNesting != 1) {
      finishWord();
      return 0;
    }
    if (tag == "thead" || tag == "tbody" || tag == "tfoot") {
      if (inCell) finishLine();
      inCell = false;
      inRowGroup = !closing;
      groupState = tableState;
      if (!closing) {
        applyWeightAndSlant(groupState, resolveTag(tag, 0));  // the layout ignores its font-size, as for a row
      }
    } else if (tag == "tr" && !closing) {
      if (inCell) finishLine();
      inCell = false;
      column = -1;
      rowState = groupState;
      applyWeightAndSlant(rowState, resolveTag(tag, inRowGroup ? 1 : 0));  // a row's font-size has no effect
      lastCellTag = 0;
    } else if (tag == "td" || tag == "th") {
      if (inCell) finishLine();
      inCell = !closing;
      if (!closing) {
        // Spanning cells lay out as stacked rows, so they don't shape the grid.
        skipCell = parseTableSpan(std::string(attribute("colspan")).c_str()) > 1 ||
                   parseTableSpan(std::string(attribute("rowspan")).c_str()) > 1;
        if (++column >= static_cast<int>(MAX_GRID_TABLE_COLUMNS)) return -1;
        out.columns = static_cast<uint8_t>(std::max<int>(out.columns, column + 1));
        inlineLevel = 0;
        if (!skipCell) {
          resolveCell(tag);
          useState(cellState);
          out.padding[column] = std::max(out.padding[column], cellPadding);
        }
      }
    } else if (tag == "br") {
      finishLine();
    } else if (tag == "p" || tag == "div" || tag == "li" || (tag.size() == 2 && tag[0] == 'h')) {
      finishWord();  // block markup inside a cell collapses to a word boundary
    } else if (inCell && !skipCell && nameLength > 0 && name[0] != '!' && name[0] != '?' && !selfClosing &&
               tag != "img" && tag != "hr" && tag != "wbr") {
      flushChunk();  // the word goes on in the new style
      const auto openState = [&]() -> const TextState& {
        return inlineLevel == 0 ? cellState : inlineStates[std::min(inlineLevel, MAX_INLINE_LEVELS) - 1];
      };
      if (closing) {
        if (inlineLevel > 0) --inlineLevel;
      } else {
        TextState state = openState();
        const CssStyle css = resolveTag(tag, (inRowGroup ? 3 : 2) + inlineLevel);
        applyWeightAndSlant(state, css);
        if (tag == "b" || tag == "strong") state.bold = true;
        if (tag == "i" || tag == "em") state.italic = true;
        if (!css.hasFontSize() && tag == "big") state.scale *= 1.2f;
        if (!css.hasFontSize() && tag == "small") state.scale *= 0.83f;
        applySize(state, css);
        if (inlineLevel < MAX_INLINE_LEVELS) inlineStates[inlineLevel] = state;
        ++inlineLevel;
      }
      useState(openState());
    }
    return 0;
  };

  size_t scanned = 0;
  while (scanned < MAX_SCAN_BYTES) {
    const size_t count = file.read(buffer, sizeof(buffer));
    if (count == 0) return false;
    scanned += count;
    for (size_t i = 0; i < count; ++i) {
      const char c = buffer[i];
      if (inTag) {
        if (quote) {
          if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
          quote = c;
        } else if (c == '>') {
          inTag = false;
          const int result = handleTag();
          if (result != 0) return result > 0 && out.columns >= 2;
          continue;
        }
        lastTagChar = c;
        if (tagLength + 1 < sizeof(tagText)) {
          tagText[tagLength++] = c;
        }
        continue;
      }
      if (c == '<') {
        inTag = true;
        tagLength = 0;
        lastTagChar = 0;
        continue;
      }
      if (!inCell || skipCell || tableNesting != 1) continue;
      if (entityLength > 0) {
        if (entityLength + 1 < sizeof(entity)) entity[entityLength++] = c;
        if (c != ';') continue;
        entity[entityLength] = '\0';
        const std::string text = tableEntityText(entity, entityLength);
        entityLength = 0;
        if (text.size() == 1 && isWhitespace(text[0])) {
          finishWord();
          continue;
        }
        if (wordLength + text.size() >= sizeof(word)) flushChunk();
        if (text.size() < sizeof(word)) {
          memcpy(word + wordLength, text.data(), text.size());
          wordLength += text.size();
        }
        continue;
      }
      if (c == '&') {
        entity[0] = c;
        entityLength = 1;
        continue;
      }
      if (isWhitespace(c)) {
        finishWord();
        continue;
      }
      // Flush between characters, never inside a UTF-8 sequence.
      const bool startsCharacter = (static_cast<unsigned char>(c) & 0xC0) != 0x80;
      if (wordLength + (startsCharacter ? 4 : 1) >= sizeof(word)) flushChunk();
      word[wordLength++] = c;
    }
  }
  return false;
}

// Distributes the viewport across columns the way CSS auto table layout does:
// natural widths when they fit, otherwise each column keeps its longest word and
// shares the rest in proportion to how much wrapping it would otherwise need.
void ChapterHtmlSlimParser::planTableColumns(const TableColumnMeasure& measure) {
  tableColumnCount = 0;
  const int columns = measure.columns;
  if (columns < 2 || columns > static_cast<int>(MAX_GRID_TABLE_COLUMNS)) return;
  const int available = viewportWidth;
  int padding[MAX_GRID_TABLE_COLUMNS];
  int minWidth[MAX_GRID_TABLE_COLUMNS];
  int prefWidth[MAX_GRID_TABLE_COLUMNS];
  int minTotal = 0;
  int prefTotal = 0;
  for (int c = 0; c < columns; ++c) {
    padding[c] = std::max<int>(measure.padding[c], TABLE_CELL_HORIZONTAL_PADDING * 2);
    minWidth[c] = std::max<int>(measure.minWidth[c], 1) + padding[c];
    prefWidth[c] = std::max(minWidth[c], measure.prefWidth[c] + padding[c]);
    minTotal += minWidth[c];
    prefTotal += prefWidth[c];
  }
  // A CJK column can break after almost any character. Keep short entries on one line instead, with
  // as many characters per column as fit.
  const int cjkCell = renderer.getCjkCellWidth(fontId);
  for (int chars = TABLE_CJK_COLUMN_CHARS; chars > 1; --chars) {
    int widened[MAX_GRID_TABLE_COLUMNS];
    int total = 0;
    for (int c = 0; c < columns; ++c) {
      widened[c] =
          measure.breaksCjk[c]
              ? std::max(minWidth[c], std::min(prefWidth[c], chars * std::max<int>(measure.cjkCell[c], cjkCell) +
                                                                 (chars - 1) * characterSpacing + padding[c]))
              : minWidth[c];
      total += widened[c];
    }
    if (total > available) continue;
    std::copy_n(widened, columns, minWidth);
    minTotal = total;
    break;
  }
  // Empty columns never shrink: there is only padding in them.
  int emptyTotal = 0;
  for (int c = 0; c < columns; ++c) {
    if (measure.minWidth[c] == 0) emptyTotal += minWidth[c];
  }
  if (emptyTotal >= available) return;
  int assigned = 0;
  for (int c = 0; c < columns; ++c) {
    int width;
    if (prefTotal <= available) {
      width = prefWidth[c] + (available - prefTotal) * prefWidth[c] / prefTotal;
    } else if (minTotal <= available) {
      width = minWidth[c] + (available - minTotal) * (prefWidth[c] - minWidth[c]) / (prefTotal - minTotal);
    } else if (measure.minWidth[c] == 0) {
      width = minWidth[c];
    } else {
      width = (available - emptyTotal) * minWidth[c] / (minTotal - emptyTotal);
    }
    if (c + 1 == columns) width = available - assigned;
    if (width <= padding[c]) return;  // no room for text: let the rows stack
    tableColumnWidths[c] = static_cast<uint16_t>(width);
    assigned += width;
  }
  tableColumnCount = static_cast<uint8_t>(columns);
}

void ChapterHtmlSlimParser::finishTableRow() {
  if (stopRequested) return;
  closeTableCell();

  if (tableRowCells.empty()) {
    if (tableRowStacked) {
      addTableRowSeparator();
    }
    tableRowStacked = false;
    return;
  }

  const int16_t lineHeight =
      std::max<int16_t>(1, static_cast<int16_t>(renderer.getLineHeight(fontId, lineCompression)));
  const size_t columnCount = tableRowCells.size();
  const bool planned = tableColumnCount == columnCount;
  uint16_t columnWidths[MAX_GRID_TABLE_COLUMNS] = {};
  bool fitsGrid = columnCount >= 2;
  int16_t topPadding[MAX_GRID_TABLE_COLUMNS] = {};
  int maxTopPadding = 0;
  int maxBottomPadding = 0;
  for (size_t column = 0; column < columnCount; ++column) {
    columnWidths[column] = planned ? tableColumnWidths[column] : static_cast<uint16_t>(viewportWidth / columnCount);
    // Equal columns keep enough width for a few glyphs so ordinary three-column tables stay
    // tabular in portrait; planned columns already fit their longest word.
    const auto& style = tableRowCells[column]->getBlockStyle();
    topPadding[column] = style.paddingTop;
    maxTopPadding = std::max<int>(maxTopPadding, style.paddingTop);
    maxBottomPadding = std::max<int>(maxBottomPadding, style.paddingBottom);
    fitsGrid = fitsGrid && columnWidths[column] > style.paddingLeft + style.paddingRight &&
               (planned || columnWidths[column] >= lineHeight * TABLE_MIN_CELL_WIDTH_LINE_HEIGHTS);
  }
  if (!fitsGrid) {
    fallbackTableRowToStacked();
    addTableRowSeparator();
    tableRowStacked = false;
    return;
  }
  const bool rowIsRtl = tableRowRtl;
  // Left edge of a logical column; RTL rows mirror the column order.
  const auto columnX = [&](const size_t column) {
    int x = 0;
    for (size_t other = 0; other < columnCount; ++other) {
      if (rowIsRtl ? other > column : other < column) x += columnWidths[other];
    }
    return x;
  };
  for (auto& lines : tableCellLines) {
    lines.clear();
  }
  tableLineVisibleOffsets.clear();
  size_t maxLineCount = 0;

  for (size_t column = 0; column < columnCount; ++column) {
    auto& lines = tableCellLines[column];
    // Reserve from this cell's size, rather than the full row budget for every column.
    const size_t estimatedLines = tableRowCells[column]->size() * 2;
    lines.reserve(estimatedLines);
    tableLineVisibleOffsets.reserve(estimatedLines);
    const int cellFontId = prepareBlockFont(*tableRowCells[column], tableRowCells[column]->getBlockStyle().fontScale);
    tableRowCells[column]->layoutAndExtractLines(
        renderer, cellFontId,
        static_cast<uint16_t>(columnWidths[column] - tableRowCells[column]->getBlockStyle().paddingLeft -
                              tableRowCells[column]->getBlockStyle().paddingRight),
        [this, &lines](std::unique_ptr<TextBlock> line, const uint32_t offset) {
          const size_t lineIndex = lines.size();
          lines.push_back(std::move(line));
          if (tableLineVisibleOffsets.size() <= lineIndex) {
            tableLineVisibleOffsets.resize(lineIndex + 1, UINT32_MAX);
          }
          tableLineVisibleOffsets[lineIndex] = std::min(tableLineVisibleOffsets[lineIndex], offset);
        },
        true, characterSpacing, wordSpacingPercent);
    maxLineCount = std::max(maxLineCount, lines.size());
  }
  // Cell layout itself can drop lines (TextBlock arena OOM in extractLine);
  // latch that before the cells are destroyed.
  for (const auto& cell : tableRowCells) {
    if (cell && cell->hadDroppedWords()) layoutOom = true;
  }
  tableRowCells.clear();
  const auto clearLayoutLines = [this]() {
    for (auto& lines : tableCellLines) {
      lines.clear();
    }
    tableLineVisibleOffsets.clear();
  };

  // Bordered tables frame every cell. Boxes overlap their neighbours by one pixel so
  // shared edges draw as a single line; a row split by a page break is framed per page.
  CssBorderSide cellBorder = tableBorder;
  cellBorder.width = std::min<uint8_t>(cellBorder.width, 3);
  const bool bordered = cellBorder.visible();
  const int16_t cellGap = bordered ? static_cast<int16_t>(cellBorder.width + 2) : 0;
  int sliceTop = -1;
  const auto frameCells = [&](const int top, const int bottom) {
    const CssBorderSide sides[4] = {cellBorder, cellBorder, cellBorder, cellBorder};
    const int height = std::min(bottom + 1, static_cast<int>(viewportHeight)) - top;
    if (height <= 0) return;
    for (size_t column = 0; column < columnCount; ++column) {
      const int x = columnX(column);
      const int width = x + columnWidths[column] >= viewportWidth ? viewportWidth - x : columnWidths[column] + 1;
      auto box = makeUniqueNoThrow<PageBorderBox>(static_cast<uint16_t>(width), static_cast<uint16_t>(height), sides,
                                                  false, static_cast<int16_t>(x), static_cast<int16_t>(top));
      if (!box) {
        LOG_ERR("EHP", "OOM: table cell border");
        return;
      }
      currentPage->elements.push_back(std::move(box));
    }
  };

  int16_t lastRowOverhang = 0;
  for (size_t lineIndex = 0; lineIndex < maxLineCount; ++lineIndex) {
    const uint32_t lineVisibleOffset =
        lineIndex < tableLineVisibleOffsets.size() ? tableLineVisibleOffsets[lineIndex] : visibleTextOffset;
    int16_t rowLineHeight = lineHeight;
    int16_t rowContentHeight = lineHeight;
    for (size_t column = 0; column < columnCount; ++column) {
      if (lineIndex < tableCellLines[column].size()) {
        const TextBlock& line = *tableCellLines[column][lineIndex];
        const int lineFontId = line.blockFontId(fontId);
        const int spacedHeight = renderer.getLineHeight(lineFontId, lineCompression);
        const int height = spacedHeight + line.extraAscent(renderer, fontId) +
                           line.getRubyShift(renderer.getFontAscenderSize(lineFontId));
        rowLineHeight = std::max<int16_t>(rowLineHeight, static_cast<int16_t>(height));
        const int contentHeight = height + std::max(0, renderer.getLineHeight(lineFontId) - spacedHeight);
        rowContentHeight = std::max<int16_t>(rowContentHeight, static_cast<int16_t>(contentHeight));
      }
    }

    // A bordered table's frame starts below the previous line's glyphs.
    if (sliceTop < 0 && bordered) {
      currentPageNextY = static_cast<int16_t>(std::max<int>(currentPageNextY, lastLineGlyphBottom()));
    }
    const int topGap = sliceTop < 0 ? maxTopPadding + cellGap : 0;
    const int bottomGap = maxBottomPadding + cellGap;
    const bool pageFull = currentPage && !currentPage->elements.empty() &&
                          currentPageNextY + topGap + rowContentHeight + bottomGap > viewportHeight;
    if (!currentPage || pageFull) {
      if (pageFull) {
        if (bordered && sliceTop >= 0) frameCells(sliceTop, currentPageNextY + lastRowOverhang + bottomGap);
        sliceTop = -1;
        setCurrentPageVisibleOffset(lineVisibleOffset);
        emitCurrentPage();
        completedPageCount++;
        if (stopRequested) {
          clearLayoutLines();
          return;
        }
      }
      currentPage = makeUniqueNoThrow<Page>();
      if (!currentPage) {
        LOG_ERR("EHP", "OOM: page for table row");
        clearLayoutLines();
        return;
      }
      currentPageNextY = 0;
      currentPageVisibleOffsetSet = false;
    }

    if (sliceTop < 0) {
      sliceTop = currentPageNextY;
      currentPageNextY = static_cast<int16_t>(currentPageNextY + cellGap + maxTopPadding);
    }
    const int16_t rowY = currentPageNextY;
    const size_t requiredCapacity = currentPage->elements.size() + columnCount;
    if (currentPage->elements.capacity() < requiredCapacity) {
      const size_t linesThatFit =
          std::max<size_t>(1, static_cast<size_t>((viewportHeight - currentPageNextY) / rowLineHeight));
      const size_t linesToReserve = std::min(maxLineCount - lineIndex, linesThatFit);
      currentPage->elements.reserve(currentPage->elements.size() + linesToReserve * columnCount + 1);
    }
    for (size_t column = 0; column < columnCount; ++column) {
      if (lineIndex >= tableCellLines[column].size()) {
        continue;
      }

      auto& line = tableCellLines[column][lineIndex];
      auto style = line->getBlockStyle();
      style.marginLeft = static_cast<int16_t>(columnX(column));
      line->setBlockStyle(style);

      currentPageNextY = static_cast<int16_t>(rowY - maxTopPadding + topPadding[column]);
      addLineToPage(std::move(line), lineVisibleOffset);
    }
    currentPageNextY = static_cast<int16_t>(rowY + rowLineHeight);
    lastRowOverhang = rowContentHeight - rowLineHeight;
  }

  currentPageNextY =
      static_cast<int16_t>(std::min<int>(currentPageNextY + lastRowOverhang + maxBottomPadding, viewportHeight));
  keepWithNextLines = 0;
  if (bordered && sliceTop >= 0 && currentPage) {
    currentPageNextY = static_cast<int16_t>(std::min<int>(currentPageNextY + cellGap, viewportHeight));
    frameCells(sliceTop, currentPageNextY);
  } else {
    addTableRowSeparator();
  }
  tableRowStacked = false;
  clearLayoutLines();
}

// Vertical writing turns the physical top and bottom into the line's start and end: every
// column of every paragraph inside <div class="start-5em"> (margin-top: 5em under .vrtl) starts
// 5em down. The style stack only carried left/right insets to descendants, as horizontal flow
// needs, so the top inset reached the first child alone (through the deposit on the empty
// block) and the rest started at the column head (2026-09-26). Here it accumulates like the
// horizontal insets do; the first child's deposit merge takes the max, so it is not doubled.
static BlockStyle inheritColumnInsets(const BlockStyle& parent, BlockStyle child) {
  child.marginTop = static_cast<int16_t>(child.marginTop + parent.marginTop);
  child.paddingTop = static_cast<int16_t>(child.paddingTop + parent.paddingTop);
  child.marginBottom = static_cast<int16_t>(child.marginBottom + parent.marginBottom);
  child.paddingBottom = static_cast<int16_t>(child.paddingBottom + parent.paddingBottom);
  return child;
}

void XMLCALL ChapterHtmlSlimParser::startElement(void* userData, const XML_Char* name, const XML_Char** atts) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->stopRequested) return;
  self->visibleTextScope.enterElement(name);

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    self->depth += 1;
    return;
  }

  if (strcmp(name, "p") == 0) {
    self->xpathParagraphIndex++;
  }
  if (strcmp(name, "li") == 0) {
    self->xpathListItemIndex++;
  }

  // Extract class, style, id, dir and hidden attributes for CSS/RTL processing
  std::string classAttr;
  std::string styleAttr;
  std::string dirAttr;
  const char* idAttr = "";
  bool hasHiddenAttr = false;
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "class") == 0) {
        classAttr = atts[i + 1];
      } else if (strcmp(atts[i], "style") == 0) {
        styleAttr = atts[i + 1];
      } else if (strcmp(atts[i], "id") == 0) {
        // Defer both anchor recording and TOC page breaks until startNewTextBlock,
        // after the previous block is flushed to pages via makePages().
        //
        // Skip IDs on non-navigable inline elements (e.g. <span>): reading-system
        // converters can inject tens of thousands of them per chapter, exhausting the heap. TOC anchors are
        // always recorded regardless of element type, since they drive page breaks.
        const char* idValue = atts[i + 1];
        idAttr = idValue;
        const bool isTocAnchor =
            std::find(self->tocAnchors.begin(), self->tocAnchors.end(), idValue) != self->tocAnchors.end();
        if (isTocAnchor || (!isNonNavigableInlineElement(name) && self->anchorData.size() < MAX_ANCHORS_PER_CHAPTER)) {
          // Flush a displaced anchor before overwriting. Consecutive non-block elements
          // (e.g. <aside id="fn1">text</aside><aside id="fn2">) with no intervening block
          // never trigger startNewTextBlock, so fn1 gets silently overwritten. That leaves
          // fn1 missing from the anchor map -> getPageForAnchor returns nullopt -> reader
          // lands at page 0 (section start) instead of the footnote.
          if (!self->pendingAnchorId.empty()) {
            self->flushPendingAnchor();
          }
          self->pendingAnchorId = idValue;
        }
      } else if (strcmp(atts[i], "dir") == 0) {
        dirAttr = atts[i + 1];
      } else if (strcmp(atts[i], "hidden") == 0) {
        hasHiddenAttr = true;
      }
    }
  }

  auto centeredBlockStyle = BlockStyle();
  centeredBlockStyle.textAlignDefined = true;
  centeredBlockStyle.alignment = CssTextAlign::Center;

  // Compute CSS style for this element early so display:none can short-circuit
  // before tag-specific branches emit any content or metadata.
  CssStyle cssStyle;
  if (self->cssParser) {
    const auto elementDepth = static_cast<size_t>(self->depth);
    cssStyle = self->cssParser->resolveStyle(name, classAttr, idAttr, self->cssAncestors.data(),
                                             elementDepth <= MAX_CSS_ANCESTORS ? elementDepth : 0);
    if (elementDepth < MAX_CSS_ANCESTORS) {
      self->cssAncestors[elementDepth] = CssParser::makeAncestor(name, classAttr, idAttr);
    }
    if (!styleAttr.empty()) {
      CssStyle inlineStyle = CssParser::parseInlineStyle(styleAttr);
      cssStyle.applyOver(inlineStyle);
    }
  }

  // Resolve explicit inheritance after the cascade, before this element changes the active style.
  switch (cssStyle.fontWeight) {
    case CssFontWeight::Normal:
    case CssFontWeight::Bold:
      break;
    case CssFontWeight::Inherit:
      cssStyle.fontWeight =
          (self->effectiveBold || self->boldUntilDepth < self->depth) ? CssFontWeight::Bold : CssFontWeight::Normal;
      break;
  }
  switch (cssStyle.fontStyle) {
    case CssFontStyle::Normal:
    case CssFontStyle::Italic:
      break;
    case CssFontStyle::Inherit:
      cssStyle.fontStyle =
          (self->effectiveItalic || self->italicUntilDepth < self->depth) ? CssFontStyle::Italic : CssFontStyle::Normal;
      break;
  }

  if (strcmp(name, "pre") == 0 && !cssStyle.defined.whiteSpace) {
    cssStyle.preserveWhitespace = true;
    cssStyle.defined.whiteSpace = 1;
  }

  // HTML hidden attribute overrides CSS display.
  if (hasHiddenAttr) {
    cssStyle.display = CssDisplay::None;
    cssStyle.defined.display = 1;
  }

  // HTML dir attribute overrides CSS direction (case-insensitive per HTML spec)
  if (!dirAttr.empty()) {
    if (strcasecmp(dirAttr.c_str(), "rtl") == 0) {
      cssStyle.direction = CssTextDirection::Rtl;
      cssStyle.defined.direction = 1;
    } else if (strcasecmp(dirAttr.c_str(), "ltr") == 0) {
      cssStyle.direction = CssTextDirection::Ltr;
      cssStyle.defined.direction = 1;
    }
  }

  // Direction is inherited in HTML/CSS. If this element does not define one, carry
  // the currently active inherited direction into its computed style.
  if (!cssStyle.hasDirection() && self->effectiveDirectionDefined) {
    cssStyle.direction = self->effectiveDirection;
    cssStyle.defined.direction = 1;
  }

  // Skip elements with display:none before all fast paths (tables, links, etc.).
  if (cssStyle.hasDisplay() && cssStyle.display == CssDisplay::None) {
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Buffer one simple row; oversized rows fall back to full-width flow.
  if (strcmp(name, "table") == 0) {
    // Flatten nested content without allocating a recursive row buffer.
    if (self->tableDepth > 0) {
      if (self->tableDepth == 1 && self->insideTableCell && self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->nextWordContinues = false;
      self->tableDepth += 1;
      self->depth += 1;
      return;
    }

    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
      self->currentTextBlock.reset();
    }
    self->flushPendingAnchor();
    self->inlineSize = InlineSizeState{};
    self->dropCap.firstLetterPending = false;
    self->pushBlockTextStyleEntry(cssStyle);
    self->tableDepth = 1;
    self->insideTableCell = false;
    self->tableRowStacked = false;
    self->tableRowRtl = cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl;
    self->tableRowsSpannedRemaining = 0;
    self->tableRowTextBytes = 0;
    self->tableRowCells.clear();
    self->tableRowCells.reserve(MAX_GRID_TABLE_COLUMNS);
    self->tableBorder = CssBorderSide{};
    self->tableColumnCount = 0;
    if (self->xmlParser_ && !self->isVertical) {  // vertical books stack their cells
      // Rows stream in one at a time, so plan shared column widths from the raw markup first.
      HalFile tableFile;
      TableColumnMeasure measure;
      if (Storage.openFileForRead("EHP", self->filepath, tableFile) &&
          tableFile.seek(static_cast<size_t>(XML_GetCurrentByteIndex(self->xmlParser_))) &&
          self->measureTableColumns(tableFile, measure)) {
        self->planTableColumns(measure);
      }
    }
    for (const CssBorderSide* side :
         {&cssStyle.borderTop, &cssStyle.borderRight, &cssStyle.borderBottom, &cssStyle.borderLeft}) {
      if (!self->tableBorder.visible() && side->visible()) self->tableBorder = *side;
    }
    const char* borderAttr = getAttribute(atts, "border");
    if (!self->tableBorder.visible() && borderAttr && atoi(borderAttr) > 0) {
      self->tableBorder = CssBorderSide{1, CssBorderStyle::Solid};
    }
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && strcmp(name, "tr") == 0) {
    self->finishTableRow();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      // Text before the first row is typically a <caption>.
      self->makePages();
    }
    self->currentTextBlock.reset();
    self->tableRowTextBytes = 0;
    self->tableRowStacked = self->tableRowsSpannedRemaining > 0;
    self->tableRowRtl = cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl;
    if (self->tableRowsSpannedRemaining != UINT16_MAX && self->tableRowsSpannedRemaining > 0) {
      self->tableRowsSpannedRemaining--;
    }
    self->pushBlockTextStyleEntry(cssStyle);
    self->depth += 1;
    return;
  }

  if (self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->closeTableCell();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
    }
    self->currentTextBlock.reset();

    const uint16_t columnSpan = parseTableSpan(getAttribute(atts, "colspan"));
    const uint16_t rowSpan = parseTableSpan(getAttribute(atts, "rowspan"));
    if (columnSpan > 1 || rowSpan > 1) {
      self->fallbackTableRowToStacked();
    }
    if (rowSpan > 1) {
      const uint16_t remaining = rowSpan == UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(rowSpan - 1);
      self->tableRowsSpannedRemaining = std::max(self->tableRowsSpannedRemaining, remaining);
    }

    auto tableCellBlockStyle = BlockStyle();
    self->applyBlockFontScale(tableCellBlockStyle, cssStyle, name);
    const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
    const auto padding = [&](const CssLength& length, const int limit) {
      return static_cast<int16_t>(std::clamp<int>(length.toPixelsInt16(emSize, self->viewportWidth), 0, limit));
    };
    tableCellBlockStyle.paddingLeft = self->tableCellSidePadding(cssStyle.hasPaddingLeft(), cssStyle.paddingLeft);
    tableCellBlockStyle.paddingRight = self->tableCellSidePadding(cssStyle.hasPaddingRight(), cssStyle.paddingRight);
    tableCellBlockStyle.paddingTop = padding(cssStyle.paddingTop, self->viewportHeight / 4);
    tableCellBlockStyle.paddingBottom = padding(cssStyle.paddingBottom, self->viewportHeight / 4);
    tableCellBlockStyle.textAlignDefined = true;
    tableCellBlockStyle.alignment =
        cssStyle.hasTextAlign()
            ? cssStyle.textAlign
            : (self->effectiveTextAlignDefined
                   ? self->effectiveTextAlign
                   : (cssStyle.hasDirection() && cssStyle.direction == CssTextDirection::Rtl ? CssTextAlign::Right
                                                                                             : CssTextAlign::Left));
    if (cssStyle.hasDirection()) {
      tableCellBlockStyle.directionDefined = true;
      tableCellBlockStyle.isRtl = cssStyle.direction == CssTextDirection::Rtl;
    }

    self->currentTextBlock =
        makeUniqueNoThrow<ParsedText>(self->hyphenationEnabled, self->focusReadingEnabled, tableCellBlockStyle,
                                      // A cell is not a paragraph: no first-line indent.
                                      self->isVertical ? self->paragraphIndentSpaces : 0);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: table cell");
      self->skipUntilDepth = self->depth;
      self->depth += 1;
      return;
    }
    for (const CssBorderSide* side :
         {&cssStyle.borderTop, &cssStyle.borderRight, &cssStyle.borderBottom, &cssStyle.borderLeft}) {
      if (!self->tableBorder.visible() && side->visible()) self->tableBorder = *side;
    }
    self->pushBlockStyle(tableCellBlockStyle);
    self->insideTableCell = true;
    self->capitalizePending = true;
    self->wordsExtractedInBlock = 0;
    self->flushPendingAnchor();
    self->pushBlockTextStyleEntry(cssStyle);

    if (strcmp(name, "th") == 0 && (!cssStyle.hasFontWeight() || cssStyle.fontWeight == CssFontWeight::Bold)) {
      self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    }

    self->depth += 1;
    return;
  }

  if (self->tableDepth >= 1 && self->insideTableCell &&
      (isHeaderOrBlock(name) || strcmp(name, "hr") == 0 || matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS)))) {
    // ponytail: rich cells use full-width flow; keep a grid only for plain inline content.
    if (self->partWordBufferIndex > 0) self->flushPartWordBuffer();
    self->fallbackTableRowToStacked();
  }

  if (matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS))) {
    std::string src;
    std::string alt;
    if (atts != nullptr) {
      for (int i = 0; atts[i]; i += 2) {
        if (strcmp(atts[i], "src") == 0) {
          src = atts[i + 1];
        } else if (src.empty() && (strcmp(atts[i], "href") == 0 || strcmp(atts[i], "xlink:href") == 0)) {
          src = atts[i + 1];
        } else if (strcmp(atts[i], "alt") == 0) {
          alt = atts[i + 1];
        }
      }

      const size_t fragmentPos = src.find('#');
      if (fragmentPos != std::string::npos) {
        src.resize(fragmentPos);
      }

      // imageRendering: 0=display, 1=placeholder (alt text only), 2=suppress entirely
      if (self->imageRendering == 2) {
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }

      if (!src.empty() && self->imageRendering != 1) {
        LOG_DBG("EHP", "Found image: src=%s", src.c_str());

        {
          // Resolve the image path relative to the HTML file
          std::string resolvedPath = FsHelpers::normalisePath(FsHelpers::decodeUriEscapes(self->contentBase + src));

          if (ImageDecoderFactory::isFormatSupported(resolvedPath)) {
            // Create a unique filename for the cached image
            std::string ext;
            size_t extPos = resolvedPath.rfind('.');
            if (extPos != std::string::npos) {
              ext = resolvedPath.substr(extPos);
            }
            std::string cachedImagePath = self->imageBasePath + std::to_string(self->imageCounter++) + ext;

            {
              // Probe the dimensions from the entry's first bytes (early-aborted
              // inflate, a few KB) instead of extracting the whole image now —
              // extraction is deferred to the first render of the page (see
              // ImageBlock's lazy extractor). This is what keeps first-open of an
              // image-heavy chapter from stalling for seconds per image.
              ImageDimensions dims = {0, 0};
              ImageDimsProbe headerProbe;
              {
                // The probe reads only the first bytes, but starting the inflate still wants
                // the full 32KB window in one block, which a build's heap often lacks (19KB
                // largest block on a commercial book: every image dropped). Same loan as the
                // full extraction below.
                GfxRenderer::FrameBufferLoan probeLoan(self->renderer);
                self->epub->readItemContentsToStream(resolvedPath, headerProbe, 1024, /*allowEarlyStop=*/true);
              }
              bool gotDimensions = headerProbe.getDimensions(dims);

              if (!gotDimensions) {
                // Retry with framebuffer scratch when the heap cannot fit the inflate window.
                GfxRenderer::FrameBufferLoan probeLoan(self->renderer);
                ImageDimsProbe retryProbe;
                self->epub->readItemContentsToStream(resolvedPath, retryProbe, 1024, /*allowEarlyStop=*/true);
                gotDimensions = retryProbe.getDimensions(dims);
              }

              if (!gotDimensions) {
                // No header within the stream (rare) — fall back to extracting the
                // whole image and probing the file. That can take seconds, so
                // surface the indexing popup first (single-shot per parser).
                if (self->popupFn && !self->imagePopupFired) {
                  self->imagePopupFired = true;
                  self->popupFn();
                }
                HalFile cachedImageFile;
                bool extractSuccess = false;
                if (Storage.openFileForWrite("EHP", cachedImagePath, cachedImageFile)) {
                  {
                    // Same 32 KB inflate window as the probe; the popup is already up.
                    GfxRenderer::FrameBufferLoan extractLoan(self->renderer);
                    extractSuccess = self->epub->readItemContentsToStream(resolvedPath, cachedImageFile, 4096);
                  }
                  cachedImageFile.flush();
                  cachedImageFile.close();
                }
                if (extractSuccess) {
                  // Retry to absorb SD-card sync latency on slow cards, and to close
                  // the silent-drop bug where a single getDimensions failure was fatal.
                  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(cachedImagePath);
                  for (int attempt = 0; attempt < 3 && !gotDimensions; attempt++) {
                    if (attempt > 0) {
                      delay(50);  // Give a slow SD card time to finish syncing before retrying
                    }
                    gotDimensions = decoder && decoder->getDimensions(cachedImagePath, dims);
                  }
                } else {
                  LOG_ERR("EHP", "Failed to extract image");
                }
              }

#ifdef INPUT_DIAG
              if (!gotDimensions) {
                char line[72];
                snprintf(line, sizeof(line), "build img no-dims %.40s", resolvedPath.c_str());
                InputDiag::noteImageEvent(line);
              }
#endif
              if (gotDimensions) {
                LOG_DBG("EHP", "Image dimensions: %dx%d", dims.width, dims.height);

                int displayWidth = 0;
                int displayHeight = 0;
                const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
                const CssStyle& imgStyle = cssStyle;
                const bool hasCssHeight = imgStyle.hasImageHeight();
                const bool hasCssWidth = imgStyle.hasImageWidth();

                // Compute effective container width for percentage-based image sizes.
                // If the image is inside a block with horizontal margins/padding (e.g.
                // <div style="margin: 1em 40%">), percentage widths like width:100%
                // should resolve against the container width, not the full viewport.
                int containerWidth = self->viewportWidth;
                if (self->currentTextBlock) {
                  const int inset = self->currentTextBlock->getBlockStyle().totalHorizontalInset();
                  if (inset > 0 && inset < self->viewportWidth) {
                    containerWidth = self->viewportWidth - inset;
                  }
                }

                if (hasCssHeight && hasCssWidth && dims.width > 0 && dims.height > 0) {
                  // Both CSS height and width set: resolve both, then clamp to viewport preserving requested ratio
                  displayHeight = static_cast<int>(
                      imgStyle.imageHeight.toPixels(emSize, static_cast<float>(self->viewportHeight)) + 0.5f);
                  displayWidth =
                      static_cast<int>(imgStyle.imageWidth.toPixels(emSize, static_cast<float>(containerWidth)) + 0.5f);
                  if (displayHeight < 1) displayHeight = 1;
                  if (displayWidth < 1) displayWidth = 1;
                  if (displayWidth > containerWidth || displayHeight > self->viewportHeight) {
                    float scaleX =
                        (displayWidth > containerWidth) ? static_cast<float>(containerWidth) / displayWidth : 1.0f;
                    float scaleY = (displayHeight > self->viewportHeight)
                                       ? static_cast<float>(self->viewportHeight) / displayHeight
                                       : 1.0f;
                    float scale = (scaleX < scaleY) ? scaleX : scaleY;
                    displayWidth = static_cast<int>(displayWidth * scale + 0.5f);
                    displayHeight = static_cast<int>(displayHeight * scale + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                    if (displayHeight < 1) displayHeight = 1;
                  }
                  LOG_DBG("EHP", "Display size from CSS height+width: %dx%d", displayWidth, displayHeight);
                } else if (hasCssHeight && !hasCssWidth && dims.width > 0 && dims.height > 0) {
                  // Use CSS height (resolve % against viewport height) and derive width from aspect ratio
                  displayHeight = static_cast<int>(
                      imgStyle.imageHeight.toPixels(emSize, static_cast<float>(self->viewportHeight)) + 0.5f);
                  if (displayHeight < 1) displayHeight = 1;
                  displayWidth =
                      static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    // Rescale width to preserve aspect ratio when height is clamped
                    displayWidth =
                        static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                  }
                  if (displayWidth > containerWidth) {
                    displayWidth = containerWidth;
                    // Rescale height to preserve aspect ratio when width is clamped
                    displayHeight =
                        static_cast<int>(displayWidth * (static_cast<float>(dims.height) / dims.width) + 0.5f);
                    if (displayHeight < 1) displayHeight = 1;
                  }
                  if (displayWidth < 1) displayWidth = 1;
                  LOG_DBG("EHP", "Display size from CSS height: %dx%d", displayWidth, displayHeight);
                } else if (hasCssWidth && !hasCssHeight && dims.width > 0 && dims.height > 0) {
                  // Use CSS width (resolve % against container width) and derive height from aspect ratio
                  displayWidth =
                      static_cast<int>(imgStyle.imageWidth.toPixels(emSize, static_cast<float>(containerWidth)) + 0.5f);
                  if (displayWidth > containerWidth) displayWidth = containerWidth;
                  if (displayWidth < 1) displayWidth = 1;
                  displayHeight =
                      static_cast<int>(displayWidth * (static_cast<float>(dims.height) / dims.width) + 0.5f);
                  if (displayHeight > self->viewportHeight) {
                    displayHeight = self->viewportHeight;
                    // Rescale width to preserve aspect ratio when height is clamped
                    displayWidth =
                        static_cast<int>(displayHeight * (static_cast<float>(dims.width) / dims.height) + 0.5f);
                    if (displayWidth < 1) displayWidth = 1;
                  }
                  if (displayHeight < 1) displayHeight = 1;
                  LOG_DBG("EHP", "Display size from CSS width: %dx%d", displayWidth, displayHeight);
                } else {
                  // Scale to fit container while maintaining aspect ratio. max-width and
                  // max-height tighten those bounds when the author set them -- which is how
                  // commercial EPUBs size illustrations: of 955 vertical books surveyed the
                  // sizing came from max-* classes, never from a fixed width. Unlike
                  // width/height these only shrink: a picture already inside the bound keeps
                  // its own size.
                  int maxWidth = containerWidth;
                  int maxHeight = self->viewportHeight;
                  if (imgStyle.hasImageMaxWidth()) {
                    const int bound = static_cast<int>(
                        imgStyle.imageMaxWidth.toPixels(emSize, static_cast<float>(containerWidth)) + 0.5f);
                    if (bound > 0 && bound < maxWidth) maxWidth = bound;
                  }
                  if (imgStyle.hasImageMaxHeight()) {
                    const int bound = static_cast<int>(
                        imgStyle.imageMaxHeight.toPixels(emSize, static_cast<float>(self->viewportHeight)) + 0.5f);
                    if (bound > 0 && bound < maxHeight) maxHeight = bound;
                  }
                  float scaleX = (dims.width > maxWidth) ? (float)maxWidth / dims.width : 1.0f;
                  float scaleY = (dims.height > maxHeight) ? (float)maxHeight / dims.height : 1.0f;
                  float scale = (scaleX < scaleY) ? scaleX : scaleY;
                  if (scale > 1.0f) scale = 1.0f;

                  displayWidth = (int)(dims.width * scale);
                  displayHeight = (int)(dims.height * scale);
                  LOG_DBG("EHP", "Display size: %dx%d (scale %.2f)", displayWidth, displayHeight, scale);
                }

                // Pregenerate now, while the build owns the heap. The render path often cannot:
                // extraction wants a contiguous 32KB inflate window, and a page full of text
                // holds its glyphs while it draws (measured 24-47KB largest block), so an inline
                // gaiji on a text page came out as its frame while a picture on a page of its own
                // drew. Extraction runs on the lent framebuffer; a PNG is also decoded to its
                // .pxc by the streamed decoder. JPEG decoding stays at render time (its decoder
                // fits the render heap). Every failure leaves the lazy render-time path as the
                // fallback. GIFs are streamed from the book at render time and never extracted.
                if (!FsHelpers::hasGifExtension(cachedImagePath) &&
                    !ImageBlock::hasValidCacheFor(cachedImagePath, displayWidth, displayHeight)) {
                  if (self->popupFn && !self->imagePopupFired) {
                    self->imagePopupFired = true;
                    self->popupFn();  // draws, so before the framebuffer is lent
                  }
                  bool haveFile = false;
                  {
                    HalFile probe;
                    haveFile = Storage.exists(cachedImagePath.c_str()) &&
                               Storage.openFileForRead("EHP", cachedImagePath, probe) && probe.size() > 0;
                  }
                  if (!haveFile) {
                    HalFile outFile;
                    if (Storage.openFileForWrite("EHP", cachedImagePath, outFile)) {
                      bool extracted;
                      {
                        GfxRenderer::FrameBufferLoan loan(self->renderer);
                        extracted = self->epub->readItemContentsToStream(resolvedPath, outFile, 8192);
                      }
                      outFile.flush();
                      outFile.close();
                      if (extracted) {
                        haveFile = true;
                      } else {
                        Storage.remove(cachedImagePath.c_str());  // a partial file would pass the probe
                      }
                    }
                  }
#ifdef INPUT_DIAG
                  {
                    char line[72];
                    snprintf(line, sizeof(line), "build img %s %dx%d %.30s", haveFile ? "ok" : "extract FAIL",
                             displayWidth, displayHeight, resolvedPath.c_str());
                    InputDiag::noteImageEvent(line);
                  }
#endif
                  if (haveFile && FsHelpers::hasPngExtension(cachedImagePath)) {
                    GfxRenderer::FrameBufferLoan decodeLoan(self->renderer);
                    (void)PngStreamDecoder::decodeToCache(cachedImagePath, ImageBlock::cachePathFor(cachedImagePath),
                                                          displayWidth, displayHeight);
                  } else if (haveFile && FsHelpers::hasJpgExtension(cachedImagePath)) {
                    // A JPEG decoded at page time needs the ~18 KB decoder plus a heap floor, which a
                    // text page's glyph arena leaves no room for (a 56x756 plate inside a column
                    // failed there). Decode it into its .pxc now; the converter borrows the
                    // framebuffer for the decoder itself when the heap is short, so no loan here.
                    // Same settings as ImageBlock::render, so the page finds the cache it would
                    // have written. x/y are cache metadata only.
                    RenderConfig pregen;
                    pregen.x = 0;
                    pregen.y = 0;
                    pregen.maxWidth = displayWidth;
                    pregen.maxHeight = displayHeight;
                    pregen.useGrayscale = true;
                    pregen.useDithering = true;
                    pregen.performanceMode = false;
                    pregen.useExactDimensions = true;
                    pregen.cacheOnly = true;
                    pregen.cachePath = ImageBlock::cachePathFor(cachedImagePath);
                    ImageToFramebufferDecoder* pregenDecoder = ImageDecoderFactory::getDecoder(cachedImagePath);
                    const bool cached =
                        pregenDecoder && pregenDecoder->decodeToFramebuffer(cachedImagePath, self->renderer, pregen);
                    if (!cached) Storage.remove(pregen.cachePath.c_str());  // a partial .pxc must not be read
#ifdef INPUT_DIAG
                    {
                      char line[72];
                      snprintf(line, sizeof(line), "build jpg pxc %s %dx%d max=%u", cached ? "ok" : "FAIL",
                               displayWidth, displayHeight, static_cast<unsigned>(ESP.getMaxAllocHeap()));
                      InputDiag::noteImageEvent(line);
                    }
#endif
                  }
                }

                // Flush any pending text block so it appears before the image
                if (self->partWordBufferIndex > 0) {
                  self->flushPartWordBuffer();
                }

                // Vertical text: a character-sized image (a gaiji at 1em, a 3-4em glyph image)
                // stays in the flow as one token of its own height, in the cell its author put
                // it in -- also as a ruby base, since the ruby span counts words. Anything
                // wider than the column pitch would overlap its neighbours and still gets a
                // column of its own below; so does anything taller than half a column.
                if (self->isVertical && self->currentTextBlock && displayWidth > 0 && displayHeight > 0) {
                  const int columnPitch = self->verticalColumnWidth() + self->verticalColumnSpacing();
                  if (displayWidth <= columnPitch && displayHeight <= self->viewportHeight / 2) {
                    self->currentTextBlock->addVerticalToken(
                        InlineImageToken::encode(displayWidth, displayHeight, cachedImagePath, resolvedPath),
                        EpdFontFamily::REGULAR, VerticalTextUtils::VerticalBehavior::InlineImage,
                        self->visibleTextOffset);
                    self->depth += 1;
                    return;
                  }
                }

                if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
                  const BlockStyle parentBlockStyle = self->currentTextBlock->getBlockStyle();
                  self->startNewTextBlock(parentBlockStyle);
                }

                // Apply vertical margins from the container to the image.
                // Top margin lives on the empty text block (deposited via vertical merge
                // in startNewTextBlock). Bottom margin was stripped by withoutBottom() for
                // deferred application at element close, so read it from the stack.
                int16_t imageMarginTop = 0;
                int16_t imageMarginBottom = 0;
                if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
                  const auto& bs = self->currentTextBlock->getBlockStyle();
                  imageMarginTop = bs.topInset();
                  if (self->blockStyleStack.size() > 1) {
                    imageMarginBottom = self->blockStyleStack.back().bottomInset();
                  }
                }

                if (self->isVertical) {
                  // Tategaki: the page fills with columns advancing right-to-left, so an
                  // image consumes horizontal span from the same cursor the columns use and
                  // centres on the page's height. CSS vertical margins belong to the
                  // horizontal model; here the column gap separates image from text. An
                  // image wider than the space left moves to a fresh page, which is also how
                  // a full-page illustration naturally becomes a page of its own.
                  auto imageBlock =
                      makeUniqueNoThrow<ImageBlock>(cachedImagePath, resolvedPath, displayWidth, displayHeight);
                  if (!imageBlock) {
                    LOG_ERR("EHP", "Failed to create ImageBlock");
                    return;
                  }
                  // Before the cursor re-anchor: a break completes the page the cursor belongs to.
                  self->applyPendingPageBreak();
                  if (self->stopRequested) return;
                  if (!self->currentPage) {
                    self->currentPage.reset(new Page());
                    self->currentPageVisibleOffsetSet = false;
                  }
                  const int columnWidth = self->verticalColumnWidth();
                  const int columnSpacing = self->verticalColumnSpacing();
                  // Same re-anchor rule as addColumnToPage: the cursor belongs to a page
                  // index, not to a Page object.
                  if (self->verticalCursorPageIndex != self->completedPageCount) {
                    self->currentPageNextX =
                        static_cast<int16_t>(self->viewportWidth - columnWidth - self->verticalRubyReserve());
                    self->verticalCursorPageIndex = self->completedPageCount;
                  }
                  int rightEdge = self->currentPageNextX + columnWidth;
                  if (displayWidth > rightEdge && !self->currentPage->elements.empty()) {
                    self->completeCurrentPage();
                    if (self->stopRequested) return;
                    self->currentPageNextX =
                        static_cast<int16_t>(self->viewportWidth - columnWidth - self->verticalRubyReserve());
                    self->verticalCursorPageIndex = self->completedPageCount;
                    rightEdge = self->viewportWidth;
                  }
                  int vertX = rightEdge - displayWidth;
                  if (vertX < 0) vertX = 0;
                  int vertY = (self->viewportHeight - displayHeight) / 2;
                  if (vertY < 0) vertY = 0;
                  auto pageImage = makeUniqueNoThrow<PageImage>(std::move(imageBlock), static_cast<int16_t>(vertX),
                                                                static_cast<int16_t>(vertY));
                  if (!pageImage) {
                    LOG_ERR("EHP", "Failed to create PageImage");
                    return;
                  }
                  self->currentPage->elements.push_back(std::move(pageImage));
                  self->setCurrentPageVisibleOffset(self->visibleTextOffset);
                  // The next column starts one gap to the image's left.
                  self->currentPageNextX = static_cast<int16_t>(vertX - columnSpacing - columnWidth);
                  if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
                    BlockStyle resetStyle;
                    resetStyle.alignment = (self->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                                               ? CssTextAlign::Justify
                                               : static_cast<CssTextAlign>(self->paragraphAlignment);
                    self->currentTextBlock->setBlockStyle(resetStyle);
                  }
                  self->depth += 1;
                  return;
                }

                self->applyPendingPageBreak();
                const int clearMarginTop =
                    std::max<int>(imageMarginTop, self->lastLineGlyphBottom() - self->currentPageNextY);
                // Create page for image - only break if image won't fit remaining space
                if (self->currentPage && !self->currentPage->elements.empty() &&
                    (self->currentPageNextY + clearMarginTop + displayHeight + imageMarginBottom >
                     self->viewportHeight)) {
                  // A heading introducing the image moves with it when both fit on one page.
                  size_t carry = self->keepWithNextCarry();
                  if (carry > 0) {
                    const auto& elements = self->currentPage->elements;
                    const int carriedHeight = self->currentPageNextY - elements[elements.size() - carry]->yPos;
                    if (carriedHeight + clearMarginTop + displayHeight > self->viewportHeight) carry = 0;
                  }
                  self->breakPageCarryingLines(carry, 0, self->visibleTextOffset);
                  if (self->stopRequested) return;
                } else if (!self->currentPage) {
                  self->currentPage.reset(new Page());
                  if (!self->currentPage) {
                    LOG_ERR("EHP", "Failed to create initial page");
                    return;
                  }
                  self->currentPageNextY = 0;
                  self->currentPageVisibleOffsetSet = false;
                }

                // Apply top margin from container block. Clamp it so the image never
                // overflows the page bottom: a full-viewport-height image leaves no room
                // for the margin, and the break above only fires on non-empty pages, so a
                // fresh page would otherwise place the image at y=marginTop and run
                // marginTop pixels past viewportHeight. A large bottom reserve (status
                // bar / big screen margin) absorbs that overflow silently, but with a
                // thin reserve it crosses the physical screen edge and fails
                // ImageBlock::render's bounds check, dropping the image entirely.
                // The image starts below the previous line's glyphs; its top margin can cover them.
                imageMarginTop = static_cast<int16_t>(
                    std::max<int>(imageMarginTop, self->lastLineGlyphBottom() - self->currentPageNextY));
                if (self->currentPageNextY + imageMarginTop + displayHeight > self->viewportHeight) {
                  const int room = self->viewportHeight - displayHeight - self->currentPageNextY;
                  imageMarginTop = static_cast<int16_t>(room > 0 ? room : 0);
                }
                self->currentPageNextY += imageMarginTop;

                auto imageBlock =
                    makeUniqueNoThrow<ImageBlock>(cachedImagePath, resolvedPath, displayWidth, displayHeight);
                if (!imageBlock) {
                  LOG_ERR("EHP", "Failed to create ImageBlock");
                  self->layoutOom = true;
                  self->depth += 1;
                  return;
                }

                int xPos = (self->viewportWidth - displayWidth) / 2;
                auto pageImage = makeUniqueNoThrow<PageImage>(std::move(imageBlock), xPos, self->currentPageNextY);
                if (!pageImage) {
                  LOG_ERR("EHP", "Failed to create PageImage");
                  self->layoutOom = true;
                  self->depth += 1;
                  return;
                }
                self->currentPage->elements.push_back(std::move(pageImage));
                self->setCurrentPageVisibleOffset(self->visibleTextOffset);
                self->noteContent(self->currentPageNextY, self->currentPageNextY + displayHeight);
                self->keepWithNextLines = 0;
                self->currentPageNextY += displayHeight + imageMarginBottom;

                // The image consumed the empty block's accumulated vertical spacing.
                // Reset the block so the Vertical merge in startNewTextBlock doesn't
                // re-apply the same margins to the next text paragraph.
                if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
                  BlockStyle resetStyle;
                  resetStyle.alignment = (self->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                                             ? CssTextAlign::Justify
                                             : static_cast<CssTextAlign>(self->paragraphAlignment);
                  self->currentTextBlock->setBlockStyle(resetStyle);
                }

                self->depth += 1;
                return;
              } else {
                LOG_ERR("EHP", "Failed to get image dimensions");
                Storage.remove(cachedImagePath.c_str());
              }
            }
          }  // isFormatSupported
        }
      }

      // Fallback to alt text if image processing fails
      if (!alt.empty()) {
        alt = "[Image: " + alt + "]";
        self->startNewTextBlock(self->blockStyleStack.back()
                                    .getCombinedBlockStyle(centeredBlockStyle, BlockStyle::CombineAxis::Horizontal)
                                    .withoutBottom());
        self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
        self->depth += 1;
        self->syntheticCharacterData = true;
        self->characterData(userData, alt.c_str(), alt.length());
        self->syntheticCharacterData = false;
        // Skip any child content (skip until parent as we pre-advanced depth above)
        self->skipUntilDepth = self->depth - 1;
        return;
      }

      // No alt text, skip
      self->skipUntilDepth = self->depth;
      self->depth += 1;
      return;
    }
  }

  // Ruby tag handling
  if (strcmp(name, "ruby") == 0) {
    // <ruby> is an inline element: a base that follows text with no whitespace between them
    // continues the same visual word, exactly like <b>/<i> handling in endElement().
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->inRuby = true;
    self->rubyStartWordIndex = self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0;
    self->rubyTextBuffer.clear();
    self->depth += 1;
    return;
  }
  if (strcmp(name, "rt") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->collectingRubyText = true;
    self->depth += 1;
    return;
  }

  if (VisibleTextUtils::isNonVisibleElement(name)) {
    // start skip
    self->skipUntilDepth = self->depth;
    self->depth += 1;
    return;
  }

  // Skip blocks with role="doc-pagebreak" and epub:type="pagebreak"
  if (atts != nullptr) {
    for (int i = 0; atts[i]; i += 2) {
      if (strcmp(atts[i], "role") == 0 && strcmp(atts[i + 1], "doc-pagebreak") == 0 ||
          strcmp(atts[i], "epub:type") == 0 && strcmp(atts[i + 1], "pagebreak") == 0) {
        self->skipUntilDepth = self->depth;
        self->depth += 1;
        return;
      }
    }
  }

  // Detect internal <a href="..."> links (footnotes, cross-references)
  // Note: <aside epub:type="footnote"> elements are rendered as normal content
  // without special handling. Links pointing to them are collected as footnotes.
  if (strcmp(name, "a") == 0) {
    const char* href = getAttribute(atts, "href");

    bool isInternalLink = isInternalEpubLink(href);

    // Special case: javascript:void(0) links with data attributes
    // Example: <a href="javascript:void(0)"
    // data-xyz="{&quot;name&quot;:&quot;OPS/ch2.xhtml&quot;,&quot;frag&quot;:&quot;id46&quot;}">
    if (href && strncmp(href, "javascript:", 11) == 0) {
      isInternalLink = false;
      // TODO: Parse data-* attributes to extract actual href
    }

    if (isInternalLink) {
      // Footnote indices are block-relative, so linked rows use ordinary flow.
      if (self->tableDepth >= 1 && self->insideTableCell && !self->tableRowStacked) {
        self->fallbackTableRowToStacked();
      }

      // Flush buffer before style change
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      self->insideFootnoteLink = true;
      self->footnoteLinkDepth = self->depth;
      self->currentFootnoteLinkId = self->currentTextBlock ? self->currentTextBlock->addLinkTarget(href) : 0;
      self->currentFootnote.href[0] = '\0';
      if (self->currentFootnoteLinkId != 0) strcpy(self->currentFootnote.href, href);
      self->currentFootnote.number[0] = '\0';
      self->currentFootnoteLinkTextLen = 0;

      // Apply underline style to visually indicate the link.
      StyleStackEntry entry;
      entry.depth = self->depth;
      entry.hasTextDecoration = true;
      entry.textDecoration = CssTextDecoration::Underline;
      applyInlinePresentationToEntry(entry, cssStyle);
      applyDirectionToEntry(entry, cssStyle);
      applyVerticalAlignToEntry(entry, cssStyle);
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();

      // Skip CSS resolution — we already handled styling for this <a> tag
      self->depth += 1;
      return;
    }
  }

  const float emSize = static_cast<float>(self->renderer.getFontAscenderSize(self->fontId));
  const auto userAlignmentBlockStyle = BlockStyle::fromCssStyle(
      cssStyle, emSize, static_cast<CssTextAlign>(self->paragraphAlignment), self->viewportWidth);

  if (strcmp(name, "hr") == 0) {
    auto hrBlockStyle = BlockStyle::fromCssStyle(cssStyle, emSize, CssTextAlign::Left, self->viewportWidth);
    if (!self->embeddedStyle) {
      hrBlockStyle.marginLeft = 0;
      hrBlockStyle.marginRight = 0;
      hrBlockStyle.marginTop = 0;
      hrBlockStyle.marginBottom = 0;
      hrBlockStyle.paddingLeft = 0;
      hrBlockStyle.paddingRight = 0;
      hrBlockStyle.paddingTop = 0;
      hrBlockStyle.paddingBottom = 0;
      hrBlockStyle.textIndentDefined = false;
      hrBlockStyle.textIndent = 0;
    }
    self->emitHorizontalRule(hrBlockStyle);
    self->depth += 1;
    return;
  }

  if (matches(name, HEADER_TAGS, std::size(HEADER_TAGS))) {
    // Text running straight into a block ("text<h3>…") is still in the part-word
    // buffer; flush it into the block it belongs to before that block is replaced.
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->currentCssStyle = cssStyle;
    auto headerBlockStyle = BlockStyle::fromCssStyle(cssStyle, emSize, CssTextAlign::Center, self->viewportWidth);
    headerBlockStyle.textAlignDefined = true;
    if (self->embeddedStyle && cssStyle.hasTextAlign()) {
      headerBlockStyle.alignment = cssStyle.textAlign;
    }
    self->applyBlockFontScale(headerBlockStyle, cssStyle, name);
    headerBlockStyle.keepWithNext = true;
    self->headingDepth = std::min(self->headingDepth, self->depth);
    self->openBoxScope(headerBlockStyle, cssStyle);
    auto accumulated =
        self->blockStyleStack.back().getCombinedBlockStyle(headerBlockStyle, BlockStyle::CombineAxis::Horizontal);
    if (self->isVertical) accumulated = inheritColumnInsets(self->blockStyleStack.back(), accumulated);
    self->pushBlockStyle(accumulated);
    self->startNewTextBlock(accumulated.withoutBottom());
    self->pushBlockTextStyleEntry(cssStyle);
    self->armFirstLetterDropCap(name, classAttr, idAttr);
    self->applyFirstLineStyle(name, classAttr, idAttr);
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    self->updateEffectiveInlineStyle();
  } else if (matches(name, BLOCK_TAGS, std::size(BLOCK_TAGS))) {
    if (strcmp(name, "br") == 0) {
      if (self->partWordBufferIndex > 0) {
        // flush word preceding <br/> to currentTextBlock before calling startNewTextBlock
        self->flushPartWordBuffer();
      }
      self->breakTextLine(self->blockStyleStack.back().withoutTop().withoutBottom());
    } else {
      // Flush pending text before the new block, as the header and <br/> branches do.
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      self->currentCssStyle = cssStyle;
      auto blockStyle = userAlignmentBlockStyle;
      self->applyBlockFontScale(blockStyle, cssStyle, name);
      self->openBoxScope(blockStyle, cssStyle);
      auto accumulated =
          self->blockStyleStack.back().getCombinedBlockStyle(blockStyle, BlockStyle::CombineAxis::Horizontal);
      if (self->isVertical) accumulated = inheritColumnInsets(self->blockStyleStack.back(), accumulated);
      self->pushBlockStyle(accumulated);
      self->startNewTextBlock(accumulated.withoutBottom());
      if (!self->currentTextBlock) {
        // OOM: layoutOom is latched; bail before the <li> marker path below
        // dereferences the missing block. parseStep() fails the build.
        return;
      }
      self->pushBlockTextStyleEntry(cssStyle);
      self->updateEffectiveInlineStyle();
      if (strcmp(name, "li") != 0) self->armFirstLetterDropCap(name, classAttr, idAttr);
      self->applyFirstLineStyle(name, classAttr, idAttr);

      if (strcmp(name, "li") == 0) {
        // Innermost open <ul>/<ol> (if any) decides whether this item gets a bullet,
        // a number, or no marker at all (list-style-type: none). A malformed <li>
        // with no enclosing list falls back to the plain bullet.
        if (!self->listStack.empty() && self->listStack.back().styleNone) {
          // No marker: leave the block empty so it behaves like a normal paragraph.
        } else if (!self->listStack.empty() && self->listStack.back().ordered) {
          self->listStack.back().counter += 1;
          char marker[16];
          if (self->isVertical) {
            // A column number reads as one upright cell up to two digits (縦中横), turned beyond.
            snprintf(marker, sizeof(marker), "%d", self->listStack.back().counter);
            self->currentTextBlock->addVerticalToken(marker, EpdFontFamily::REGULAR,
                                                     strlen(marker) <= 2
                                                         ? VerticalTextUtils::VerticalBehavior::TateChuYoko
                                                         : VerticalTextUtils::VerticalBehavior::Sideways,
                                                     self->visibleTextOffset);
          } else {
            snprintf(marker, sizeof(marker), "%d.", self->listStack.back().counter);
            self->currentTextBlock->addWord(marker, EpdFontFamily::REGULAR, false, false, self->visibleTextOffset);
          }
          self->listItemBulletOnly = true;
        } else if (self->isVertical) {
          // Not the Latin bullet the horizontal path uses: see VERTICAL_LIST_MARKER.
          self->currentTextBlock->addVerticalToken(VerticalTextUtils::VERTICAL_LIST_MARKER, EpdFontFamily::REGULAR,
                                                   VerticalTextUtils::VerticalBehavior::Upright,
                                                   self->visibleTextOffset);
          self->listItemBulletOnly = true;
        } else {
          self->currentTextBlock->addWord("\xe2\x80\xa2", EpdFontFamily::REGULAR, false, false,
                                          self->visibleTextOffset);
          self->listItemBulletOnly = true;
        }
      } else if (strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0) {
        // <ul>/<ol> container accumulation: pushing the block-style stack here includes
        // the container's own margin/padding in the inset children combine with, so a
        // hanging text-indent on <li><p> children keeps the first line on the page.
        ChapterHtmlSlimParser::ListContext ctx;
        ctx.ordered = strcmp(name, "ol") == 0;
        ctx.styleNone = cssStyle.hasListStyleType() && cssStyle.listStyleType == CssListStyleType::None;
        ctx.depth = self->depth;
        self->listStack.push_back(ctx);
      }
    }
  } else if (matches(name, UNDERLINE_TAGS, std::size(UNDERLINE_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->pushDecorationStyleEntry(CssTextDecoration::Underline, cssStyle);
  } else if (matches(name, LINETHROUGH_TAGS, std::size(LINETHROUGH_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->pushDecorationStyleEntry(CssTextDecoration::LineThrough, cssStyle);
  } else if (matches(name, BOLD_TAGS, std::size(BOLD_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->boldUntilDepth = std::min(self->boldUntilDepth, self->depth);
    // Push inline style entry for bold tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasBold = true;
    entry.bold = true;
    if (cssStyle.hasFontStyle()) {
      entry.hasItalic = true;
      entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
    }
    applyTextDecorationToEntry(entry, cssStyle);
    applyInlinePresentationToEntry(entry, cssStyle);
    applyDirectionToEntry(entry, cssStyle);
    applyTextEmphasisToEntry(entry, cssStyle);
    applyTextOrientationToEntry(entry, cssStyle);
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (matches(name, ITALIC_TAGS, std::size(ITALIC_TAGS))) {
    // Flush buffer before style change so preceding text gets current style
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    self->italicUntilDepth = std::min(self->italicUntilDepth, self->depth);
    // Push inline style entry for italic tag
    StyleStackEntry entry;
    entry.depth = self->depth;  // Track depth for matching pop
    entry.hasItalic = true;
    entry.italic = true;
    if (cssStyle.hasFontWeight()) {
      entry.hasBold = true;
      entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
    }
    applyTextDecorationToEntry(entry, cssStyle);
    applyInlinePresentationToEntry(entry, cssStyle);
    applyDirectionToEntry(entry, cssStyle);
    applyTextEmphasisToEntry(entry, cssStyle);
    applyTextOrientationToEntry(entry, cssStyle);
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "sup") == 0 || strcmp(name, "sub") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
      self->nextWordContinues = true;
    }
    StyleStackEntry entry;
    entry.depth = self->depth;
    if (strcmp(name, "sup") == 0) {
      entry.hasSup = true;
      entry.sup = true;
    } else {
      entry.hasSub = true;
      entry.sub = true;
    }
    applyInlinePresentationToEntry(entry, cssStyle);
    self->inlineStyleStack.push_back(entry);
    self->updateEffectiveInlineStyle();
  } else if (strcmp(name, "span") == 0 || !isHeaderOrBlock(name)) {
    if (cssStyle.hasFontSize() && self->tableDepth == 0 && self->partWordBufferIndex == 0 && self->currentTextBlock &&
        self->currentTextBlock->isEmpty() && (!self->inlineSize.valid || self->inlineSize.open)) {
      const float base =
          self->inlineSize.valid ? self->inlineSize.scale : self->currentTextBlock->getBlockStyle().fontScale;
      self->inlineSize.scale =
          std::clamp(cssStyle.fontSize.unit == CssUnit::Rem ? cssStyle.fontSize.value : base * cssStyle.fontSize.value,
                     0.5f, 3.0f);
      if (!self->inlineSize.valid) self->inlineSize.depth = self->depth;
      self->inlineSize.valid = true;
      self->inlineSize.open = true;
    }
    // A floated or oversized span opening a paragraph is a hand-made drop cap.
    if (!self->isVertical && self->tableDepth == 0 && self->dropCap.length == 0 && self->dropCap.spanDepth < 0 &&
        self->partWordBufferIndex == 0 && self->currentTextBlock && self->currentTextBlock->isEmpty()) {
      const uint8_t lines = dropCapLines(cssStyle);
      if (lines > 0) {
        self->dropCap.spanDepth = self->depth;
        self->dropCap.lines = lines;
        self->dropCap.firstLetterPending = false;
        self->dropCap.bold =
            self->effectiveBold || (cssStyle.hasFontWeight() && cssStyle.fontWeight == CssFontWeight::Bold);
      }
    }
    // Handle span and other inline elements for CSS styling.
    const bool inheritedTableTextAlign = self->tableDepth >= 1 && cssStyle.hasTextAlign();
    // <small>/<big> default to the browser's relative sizes.
    const float tagScale = strcmp(name, "small") == 0 ? 0.83f : (strcmp(name, "big") == 0 ? 1.2f : 0.0f);
    const bool sized = cssStyle.hasFontSize() || tagScale > 0.0f;
    if (!self->bodyFontDetected && cssStyle.defined.fontFamily &&
        (strcmp(name, "html") == 0 || strcmp(name, "body") == 0)) {
      self->bodyFontFamily = cssStyle.fontFamily;
    }
    if (sized || cssStyle.hasFontWeight() || cssStyle.hasFontStyle() || cssStyle.hasTextDecoration() ||
        cssStyle.hasSmallCaps() || cssStyle.hasTextTransform() || cssStyle.defined.whiteSpace ||
        cssStyle.hasDirection() || cssStyle.hasVerticalAlign() || inheritedTableTextAlign ||
        cssStyle.defined.fontFamily || cssStyle.hasTextEmphasis() || cssStyle.hasTextOrientation()) {
      // Flush buffer before style change so preceding text gets current style
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      StyleStackEntry entry;
      entry.depth = self->depth;  // Track depth for matching pop
      if (cssStyle.hasFontWeight()) {
        entry.hasBold = true;
        entry.bold = cssStyle.fontWeight == CssFontWeight::Bold;
      }
      if (cssStyle.hasFontStyle()) {
        entry.hasItalic = true;
        entry.italic = cssStyle.fontStyle == CssFontStyle::Italic;
      }
      applyTextDecorationToEntry(entry, cssStyle);
      applyInlinePresentationToEntry(entry, cssStyle);
      applyDirectionToEntry(entry, cssStyle);
      entry.setsParagraphDirection = strcmp(name, "html") == 0 || strcmp(name, "body") == 0;
      if (inheritedTableTextAlign) {
        entry.hasTextAlign = true;
        entry.textAlign = cssStyle.textAlign;
      }
      applyVerticalAlignToEntry(entry, cssStyle);
      if (sized) {
        entry.hasFontScale = true;
        entry.fontScaleRem = cssStyle.hasFontSize() && cssStyle.fontSize.unit == CssUnit::Rem;
        entry.fontScale = cssStyle.hasFontSize() ? cssStyle.fontSize.value : tagScale;
      }
      applyTextEmphasisToEntry(entry, cssStyle);
      applyTextOrientationToEntry(entry, cssStyle);
      self->inlineStyleStack.push_back(entry);
      self->updateEffectiveInlineStyle();
    }
  }

  // Unprocessed tag, just increasing depth and continue forward
  self->depth += 1;
}

void XMLCALL ChapterHtmlSlimParser::characterData(void* userData, const XML_Char* s, const int len) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->stopRequested) return;
  // A layout pass that gave up leaves its words unconsumed, so the block only grows from here
  // and the next token push is what runs the heap out (2026-09-10 abort in addVerticalToken).
  // The build is already failed; stop taking text until parseStep notices.
  if (self->layoutOom) return;
  const bool countVisibleOffsets = self->visibleTextScope.counts() && !self->syntheticCharacterData;
  const uint32_t callbackVisibleOffset = self->visibleTextOffset;
  if (countVisibleOffsets) self->visibleTextOffset += VisibleTextUtils::countCodepoints(s, len);

  // Nested content needs an enclosing bounded cell collector.
  if (self->tableDepth > 1 && !self->insideTableCell) {
    return;
  }

  // Middle of skip
  if (self->skipUntilDepth < self->depth) {
    return;
  }

  // Collect ruby text instead of normal word processing.
  if (self->collectingRubyText) {
    self->rubyTextBuffer.append(s, len);
    return;
  }

  if (self->tableDepth == 1 && !self->insideTableCell) {
    bool onlyWhitespace = true;
    for (int i = 0; i < len; ++i) {
      if (!isWhitespace(s[i])) {
        onlyWhitespace = false;
        break;
      }
    }
    if (onlyWhitespace) {
      return;
    }
  }

  // Recreate flow storage for valid text (for example a caption) after a row.
  if (!self->currentTextBlock) {
    const BlockStyle flowStyle =
        self->blockStyleStack.empty() ? BlockStyle() : self->blockStyleStack.back().withoutBottom();
    self->currentTextBlock = makeUniqueNoThrow<ParsedText>(self->hyphenationEnabled, self->focusReadingEnabled,
                                                           flowStyle, self->paragraphIndentSpaces);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: text block for character data");
      return;
    }
    self->wordsExtractedInBlock = 0;
    self->capitalizePending = true;
  }

  // Collect footnote link display text (for the number label)
  // Skip whitespace and brackets to normalize noterefs like "[1]" → "1"
  if (self->insideFootnoteLink) {
    int start = 0;
    int end = len - 1;

    // Example input and output texts:
    // "     [  12  ]   " => "12"
    // "   turn to 256  " => "turn to 256"

    // Ignore leading whitespaces and left square brackets
    while (start < len && (isWhitespace(s[start]) || (s[start] == '['))) {
      ++start;
    }

    // Ignore trailing whitespaces and right square brackets
    while (end >= start && (isWhitespace(s[end]) || (s[end] == ']'))) {
      --end;
    }

    // Extract footnote link text
    for (int i = start; (self->currentFootnoteLinkTextLen < sizeof(self->currentFootnote.number) - 1) && (i <= end);
         ++i) {
      self->currentFootnote.number[self->currentFootnoteLinkTextLen++] = s[i];
    }
    self->currentFootnote.number[self->currentFootnoteLinkTextLen] = '\0';
  }

  if (self->inlineSize.valid && !self->inlineSize.open &&
      std::any_of(s, s + len, [](const char c) { return !isWhitespace(c); })) {
    self->inlineSize.valid = false;
  }

  uint32_t nextCodepointOffset = callbackVisibleOffset;
  for (int i = 0; i < len; i++) {
    const uint32_t codepointOffset = nextCodepointOffset;
    if (countVisibleOffsets && (static_cast<uint8_t>(s[i]) & 0xC0) != 0x80) {
      nextCodepointOffset++;
    }

    // Initial-letter capture: a drop-cap span takes all of its text; ::first-letter takes
    // leading punctuation plus the block's first letter.
    const bool capturingSpan = self->dropCap.spanDepth >= 0;
    if (capturingSpan || (self->dropCap.firstLetterPending && !isWhitespace(s[i]) && self->partWordBufferIndex == 0 &&
                          !self->insideFootnoteLink && self->currentTextBlock->isEmpty())) {
      if (isWhitespace(s[i])) {
        // Several words: not an initial letter after all.
        if (self->dropCap.length > 0) self->cancelDropCapToWord();
      } else {
        const auto lead = static_cast<uint8_t>(s[i]);
        const int codepointLength = std::min(len - i, lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4)));
        // Where the word starts if the capture is cancelled back into it.
        if (self->dropCap.length == 0) self->partWordVisibleOffset = codepointOffset;
        if (self->captureDropCapCodepoint(s + i, codepointLength)) {
          i += codepointLength - 1;
          continue;
        }
      }
    }

    if (self->effectivePreserveWhitespace && isWhitespace(s[i])) {
      self->flushPartWordBuffer();
      self->currentTextBlock->suppressFirstLineIndent();
      if (s[i] == '\n') {
        const BlockStyle style = self->currentTextBlock->getBlockStyle().withoutTop().withoutBottom();
        self->breakTextLine(style);
        if (!self->currentTextBlock) return;
      } else if (s[i] != '\r') {
        // XML normalizes line endings; tabs use a bounded four-space expansion.
        const int count = s[i] == '\t' ? 4 : 1;
        for (int space = 0; space < count; ++space) {
          self->partWordBuffer[0] = ' ';
          self->partWordBufferIndex = 1;
          self->partWordVisibleOffset = codepointOffset;
          self->flushPartWordBuffer();
        }
        self->capitalizePending = true;
      }
      continue;
    }

    if (isWhitespace(s[i])) {
      // Currently looking at whitespace, if there's anything in the partWordBuffer, flush it
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }
      // Whitespace is a real word boundary — reset continuation state
      self->nextWordContinues = false;
      self->capitalizePending = true;
      // Vertical layout needs the run kept as a separator (see flushPartWordBuffer). Only once the
      // block has content: a run before the first word of a paragraph collapses away.
      if (self->isVertical && self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
        self->pendingVerticalWhitespace = true;
        self->pendingVerticalWhitespaceSlot = self->currentSizeSlot();
      }
      // Skip the whitespace char
      continue;
    }

    // Detect U+00A0 (non-breaking space, UTF-8: 0xC2 0xA0) or
    //        U+202F (narrow no-break space, UTF-8: 0xE2 0x80 0xAF).
    //
    // Both are rendered as a visible space but must never allow a line break around them.
    // We split the no-break space into its own word token and link the surrounding words
    // with continuation flags so the layout engine treats them as an indivisible group.
    //
    // Example: "200&#xA0;Quadratkilometer" or "200&#x202F;Quadratkilometer"
    //   Input bytes:  "200\xC2\xA0Quadratkilometer"  (or 0xE2 0x80 0xAF for U+202F)
    //   Tokens produced:
    //     [0] "200"               continues=false
    //     [1] " "                 continues=true   (attaches to "200", no gap)
    //     [2] "Quadratkilometer"  continues=true   (attaches to " ", no gap)
    //
    //   The continuation flags prevent the line-breaker from inserting a line break
    //   between "200" and "Quadratkilometer". However, "Quadratkilometer" is now a
    //   standalone word for hyphenation purposes, so Liang patterns can produce
    //   "200 Quadrat-" / "kilometer" instead of the unusable "200" / "Quadratkilometer".
    if (static_cast<uint8_t>(s[i]) == 0xC2 && i + 1 < len && static_cast<uint8_t>(s[i + 1]) == 0xA0) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->partWordVisibleOffset = codepointOffset;
      self->nextWordContinues = true;  // Attach space to previous word (no break).
      self->flushPartWordBuffer();

      self->nextWordContinues = true;  // Next real word attaches to this space (no break).
      self->capitalizePending = true;

      i++;  // Skip the second byte (0xA0)
      continue;
    }

    // U+202F (narrow no-break space) — identical logic to U+00A0 above.
    if (static_cast<uint8_t>(s[i]) == 0xE2 && i + 2 < len && static_cast<uint8_t>(s[i + 1]) == 0x80 &&
        static_cast<uint8_t>(s[i + 2]) == 0xAF) {
      if (self->partWordBufferIndex > 0) {
        self->flushPartWordBuffer();
      }

      self->partWordBuffer[0] = ' ';
      self->partWordBuffer[1] = '\0';
      self->partWordBufferIndex = 1;
      self->partWordVisibleOffset = codepointOffset;
      self->nextWordContinues = true;
      self->flushPartWordBuffer();

      self->nextWordContinues = true;
      self->capitalizePending = true;

      i += 2;  // Skip the remaining two bytes (0x80 0xAF)
      continue;
    }

    // Skip Zero Width No-Break Space / BOM (U+FEFF) = 0xEF 0xBB 0xBF
    const XML_Char FEFF_BYTE_1 = static_cast<XML_Char>(0xEF);
    const XML_Char FEFF_BYTE_2 = static_cast<XML_Char>(0xBB);
    const XML_Char FEFF_BYTE_3 = static_cast<XML_Char>(0xBF);

    if (s[i] == FEFF_BYTE_1) {
      // Check if the next two bytes complete the 3-byte sequence
      if ((i + 2 < len) && (s[i + 1] == FEFF_BYTE_2) && (s[i + 2] == FEFF_BYTE_3)) {
        // Sequence 0xEF 0xBB 0xBF found!
        i += 2;    // Skip the next two bytes
        continue;  // Move to the next iteration
      }
    }

    // Skip variation selectors. These are zero-width hints about which glyph variant to
    // draw for the preceding character; they have no glyph of their own and no font
    // carries one. Left unskipped they fall through to the replacement-glyph path and
    // draw a visible tofu box per occurrence.
    //  - VS1..VS16 (U+FE00..U+FE0F = 0xEF 0xB8 0x80..0x8F). VS15/VS16 are the text/emoji
    //    presentation pair; one real book in the Kakuyomu/Narou corpus scan carried 275 of
    //    them (word-processor autocorrect commonly appends VS15 after ☆ and similar marks).
    //  - Ideographic variation selectors VS17..VS256 (U+E0100..U+E01EF = 0xF3 0xA0 0x84..0x87
    //    0x80..0xBF), which the Adobe-Japan1 / Hanyo-Denshi collections use to pick a kanji
    //    variant. The bitmap fonts have one glyph per codepoint, so the base character is
    //    drawn and the selector dropped.
    //    The source offsets still count a dropped selector, so its position is marked for the
    //    offsets of the characters after it.
    const bool textSelector = s[i] == static_cast<XML_Char>(0xEF) && i + 2 < len &&
                              s[i + 1] == static_cast<XML_Char>(0xB8) &&
                              (static_cast<unsigned char>(s[i + 2]) & 0xF0) == 0x80;
    const bool ideographicSelector = !textSelector && s[i] == static_cast<XML_Char>(0xF3) && i + 3 < len &&
                                     s[i + 1] == static_cast<XML_Char>(0xA0) &&
                                     static_cast<unsigned char>(s[i + 2]) >= 0x84 &&
                                     static_cast<unsigned char>(s[i + 2]) <= 0x87;
    if (textSelector || ideographicSelector) {
      if (countVisibleOffsets && self->currentTextBlock) {
        self->currentTextBlock->recordAbsorbedSourceOffset(codepointOffset);
      }
      i += textSelector ? 2 : 3;
      continue;
    }

    // If we're about to run out of space, then cut the word off and start a new one.
    // For CJK text (no spaces), this is the primary word-breaking mechanism.
    // We must avoid splitting multi-byte UTF-8 sequences across word boundaries,
    // otherwise the trailing bytes become orphaned continuation bytes that the
    // decoder can't interpret.
    if (self->partWordBufferIndex >= MAX_WORD_SIZE) {
      int safeLen = utf8SafeTruncateBuffer(self->partWordBuffer, self->partWordBufferIndex);

      if (safeLen < self->partWordBufferIndex && safeLen > 0) {
        // Incomplete UTF-8 sequence at the end — save it before flushing
        int overflow = self->partWordBufferIndex - safeLen;
        uint32_t safeChars = 0;
        const unsigned char* offsetPtr = reinterpret_cast<const unsigned char*>(self->partWordBuffer);
        const unsigned char* const safeEnd = offsetPtr + safeLen;
        while (offsetPtr < safeEnd) {
          utf8NextCodepoint(&offsetPtr);
          safeChars++;
        }
        const uint32_t overflowVisibleOffset =
            self->currentTextBlock ? self->currentTextBlock->sourceOffsetAfter(self->partWordVisibleOffset, safeChars)
                                   : self->partWordVisibleOffset + safeChars;
        char saved[4];
        for (int j = 0; j < overflow; j++) {
          saved[j] = self->partWordBuffer[safeLen + j];
        }
        self->partWordBufferIndex = safeLen;
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
        for (int j = 0; j < overflow; j++) {
          self->partWordBuffer[j] = saved[j];
        }
        self->partWordBufferIndex = overflow;
        self->partWordVisibleOffset = overflowVisibleOffset;
      } else {
        self->flushPartWordBuffer();
        self->nextWordContinues = true;
      }
      // Bound how far past the threshold one chunk can carry the block: checking only after
      // the whole chunk was tokenized let a 4 KB read add well over a thousand tokens (648
      // against a 320 threshold, 2026-09-10), and the layout pass then has to allocate for all
      // of them at once. This is the CJK path -- text with no spaces reaches the tokenizer only
      // when the 200-byte buffer fills, and a 3-byte character straddling that boundary leaves
      // the buffer non-empty, so the token-boundary check below never fires on it.
      self->maybeSoftFlushTextBlock();
    }

    if (self->partWordBufferIndex == 0) {
      self->partWordVisibleOffset = codepointOffset;
      // Same bound for space-separated text, which empties the buffer at every word and so
      // never reaches the size trigger above.
      self->maybeSoftFlushTextBlock();
    }
    self->partWordBuffer[self->partWordBufferIndex++] = s[i];
  }

  self->maybeSoftFlushTextBlock();
}

// Lay the block out and consume it once it is past the soft-flush threshold, keeping token
// growth bounded: CSS-heavy spans fragment text into many tiny words, so the threshold is
// lower when embedded CSS is active. The trailing line (column) is deliberately not emitted,
// so paragraph flow survives the chunk boundary. Checked while characters are added too, not
// only once a whole read has been tokenized: vertical text is one token per character, so a
// 4 KB read would otherwise carry the block over a thousand tokens past the threshold.
void ChapterHtmlSlimParser::maybeSoftFlushTextBlock() {
  // Block creation failed (OOM): nothing to soft-flush.
  if (!currentTextBlock || inRuby || stopRequested) return;
  const size_t blockWordCount = currentTextBlock->size();
  const size_t softFlushThreshold = embeddedStyle ? TEXT_BLOCK_SOFT_FLUSH_WORDS_WITH_CSS : TEXT_BLOCK_SOFT_FLUSH_WORDS;
  if (blockWordCount <= softFlushThreshold) return;

  LOG_DBG("EHP", "Text block soft flush (%u words)", static_cast<unsigned>(blockWordCount));
  if (isVertical) {
    // makePages() does this for the horizontal path; a paragraph that soft-flushes must not
    // put its first columns on the page its own break-before was meant to end.
    applyPendingPageBreak();
    if (stopRequested) return;
    // The element's bottom margin joins the block only when it closes (endElement). Columns
    // laid out now must already leave it, or a long paragraph changes height partway.
    layoutCurrentColumns(openBlockColumnHeight(), /*includeLastColumn=*/false);
    if (currentTextBlock->hadDroppedWords()) layoutOom = true;
    return;
  }
  makePages(/*includeLastLine=*/false);
}

void XMLCALL ChapterHtmlSlimParser::defaultHandlerExpand(void* userData, const XML_Char* s, const int len) {
  const auto text = VisibleTextUtils::entityText(s, len);
  if (!text.empty()) characterData(userData, text.data(), static_cast<int>(text.size()));
}

void XMLCALL ChapterHtmlSlimParser::endElement(void* userData, const XML_Char* name) {
  auto* self = static_cast<ChapterHtmlSlimParser*>(userData);
  if (self->stopRequested) return;
  self->visibleTextScope.leaveElement(name);

  // Ruby text: </rt> distributes ruby to base words, </ruby> resets ruby state
  if (strcmp(name, "rt") == 0) {
    self->collectingRubyText = false;
    if (self->inRuby && self->currentTextBlock) {
      const int currentWordCount = static_cast<int>(self->currentTextBlock->size());
      const int baseWordCount = currentWordCount - self->rubyStartWordIndex;
      std::string cleanRuby = trimAndNormalize(self->rubyTextBuffer);
      if (!cleanRuby.empty()) {
        if (baseWordCount > 0) {
          self->currentTextBlock->setRubyGroupAt(self->rubyStartWordIndex, baseWordCount, cleanRuby);
          self->rubyStartWordIndex = currentWordCount;
        } else if (self->rubyStartWordIndex > 0) {
          int leaderIdx = self->rubyStartWordIndex - 1;
          while (leaderIdx >= 0 &&
                 (self->currentTextBlock->getWordStyleAt(leaderIdx) & EpdFontFamily::RUBY_CONTINUE) != 0) {
            leaderIdx--;
          }
          if (leaderIdx >= 0) {
            std::string prevRuby = self->currentTextBlock->getRubyTextAt(leaderIdx);
            self->currentTextBlock->setRubyForWordAt(leaderIdx, prevRuby + cleanRuby);
          }
        }
      }
    }
    self->rubyTextBuffer.clear();
    // Inline close: the next base (e.g. 字 in <ruby>漢<rt>かん</rt>字<rt>じ</rt></ruby>) joins the
    // preceding one with no space. Whitespace in the source resets this in characterData().
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->nextWordContinues = true;
    }
    self->depth -= 1;
    return;
  }
  if (strcmp(name, "ruby") == 0 && self->inRuby) {
    self->inRuby = false;
    self->rubyStartWordIndex = -1;
    self->rubyTextBuffer.clear();
    // Inline close: text following </ruby> joins the annotated base with no space.
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->nextWordContinues = true;
    }
    self->depth -= 1;
    return;
  }
  // Check if any style state will change after we decrement depth
  // If so, we MUST flush the partWordBuffer with the CURRENT style first
  // Note: depth hasn't been decremented yet, so we check against (depth - 1)
  const bool willPopStyleStack =
      !self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth - 1;
  const bool willClearBold = self->boldUntilDepth == self->depth - 1;
  const bool willClearItalic = self->italicUntilDepth == self->depth - 1;

  const bool styleWillChange = willPopStyleStack || willClearBold || willClearItalic;
  const bool headerOrBlockTag = isHeaderOrBlock(name);
  const bool tableStructuralTag = isTableStructuralTag(name);
  const bool insideSkippedSubtree = self->depth - 1 >= self->skipUntilDepth;

  if (!insideSkippedSubtree && self->tableDepth > 1 && strcmp(name, "table") == 0) {
    if (self->partWordBufferIndex > 0) {
      self->flushPartWordBuffer();
    }
    self->nextWordContinues = false;
    self->tableDepth -= 1;
    self->depth -= 1;
    LOG_DBG("EHP", "nested table flattened into enclosing cell");
    return;
  }

  // Flush buffer with current style BEFORE any style changes
  if (self->partWordBufferIndex > 0) {
    // Flush if style will change OR if we're closing a block/structural element
    const bool isInlineTag = !headerOrBlockTag && !tableStructuralTag &&
                             !matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS)) && self->depth != 1;
    const bool shouldFlush = styleWillChange || headerOrBlockTag || matches(name, BOLD_TAGS, std::size(BOLD_TAGS)) ||
                             matches(name, ITALIC_TAGS, std::size(ITALIC_TAGS)) ||
                             matches(name, UNDERLINE_TAGS, std::size(UNDERLINE_TAGS)) ||
                             matches(name, LINETHROUGH_TAGS, std::size(LINETHROUGH_TAGS)) || tableStructuralTag ||
                             matches(name, IMAGE_TAGS, std::size(IMAGE_TAGS)) || self->depth == 1;

    if (shouldFlush) {
      self->flushPartWordBuffer();
      // If closing an inline element, the next word fragment continues the same visual word
      if (isInlineTag) {
        self->nextWordContinues = true;
      }
    }
  }

  // A captured letter without body text is ordinary block content.
  if (headerOrBlockTag && strcmp(name, "br") != 0 && !insideSkippedSubtree && self->currentTextBlock &&
      self->currentTextBlock->isEmpty() && self->dropCap.length > 0) {
    self->cancelDropCapToWord();
    self->flushPartWordBuffer();
  }

  self->depth -= 1;

  // The captured drop-cap letter waits for its block's layout.
  if (self->dropCap.spanDepth == self->depth) {
    self->dropCap.spanDepth = -1;
  }
  if (self->inlineSize.valid && self->inlineSize.depth == self->depth) {
    self->inlineSize.open = false;
  }

  // Closing a footnote link — create entry from collected text and href
  if (self->insideFootnoteLink && self->depth == self->footnoteLinkDepth) {
    if (self->currentFootnote.number[0] != '\0' && self->currentFootnote.href[0] != '\0') {
      FootnoteEntry entry;
      strncpy(entry.number, self->currentFootnote.number, sizeof(entry.number) - 1);
      entry.number[sizeof(entry.number) - 1] = '\0';
      strncpy(entry.href, self->currentFootnote.href, sizeof(entry.href) - 1);
      entry.href[sizeof(entry.href) - 1] = '\0';
      int wordIndex =
          self->wordsExtractedInBlock + (self->currentTextBlock ? static_cast<int>(self->currentTextBlock->size()) : 0);
      self->pendingFootnotes.push_back({wordIndex, entry});
    }
    self->insideFootnoteLink = false;
    self->currentFootnoteLinkId = 0;
  }

  // Leaving skip
  if (self->skipUntilDepth == self->depth) {
    self->skipUntilDepth = INT_MAX;
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && (strcmp(name, "td") == 0 || strcmp(name, "th") == 0)) {
    self->closeTableCell();
    self->nextWordContinues = false;
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && (strcmp(name, "tr") == 0)) {
    self->finishTableRow();
    self->nextWordContinues = false;
  }

  if (!insideSkippedSubtree && self->tableDepth == 1 && strcmp(name, "table") == 0) {
    self->finishTableRow();
    if (self->currentTextBlock && !self->currentTextBlock->isEmpty()) {
      self->makePages();
    }
    self->currentTextBlock.reset();
    self->tableDepth = 0;
    self->insideTableCell = false;
    self->tableRowStacked = false;
    self->tableRowsSpannedRemaining = 0;
    self->tableRowTextBytes = 0;
    self->tableRowCells.clear();
    self->nextWordContinues = false;

    const BlockStyle flowStyle =
        self->blockStyleStack.empty() ? BlockStyle() : self->blockStyleStack.back().withoutBottom();
    self->currentTextBlock = makeUniqueNoThrow<ParsedText>(self->hyphenationEnabled, self->focusReadingEnabled,
                                                           flowStyle, self->paragraphIndentSpaces);
    if (!self->currentTextBlock) {
      LOG_ERR("EHP", "OOM: text block after table");
    }
    self->wordsExtractedInBlock = 0;
    self->capitalizePending = true;
  }

  // Leaving bold tag
  if (self->boldUntilDepth == self->depth) {
    self->boldUntilDepth = INT_MAX;
  }

  // Leaving heading: the block opened after it hyphenates again
  if (self->headingDepth == self->depth) {
    self->headingDepth = INT_MAX;
  }

  // Leaving italic tag
  if (self->italicUntilDepth == self->depth) {
    self->italicUntilDepth = INT_MAX;
  }

  // Pop from inline style stack if we pushed an entry at this depth
  // This handles all inline elements: b, i, u, span, etc.
  if (!self->inlineStyleStack.empty() && self->inlineStyleStack.back().depth == self->depth) {
    self->inlineStyleStack.pop_back();
    self->updateEffectiveInlineStyle();
  }

  // Clear block style when leaving header or block elements
  if (headerOrBlockTag && !insideSkippedSubtree) {
    self->currentCssStyle.reset();
    self->updateEffectiveInlineStyle();

    // br is self-closing and not a container — it doesn't push/pop the stack.
    if (strcmp(name, "br") != 0 && self->blockStyleStack.size() > 1) {
      // Apply closing element's bottom margin to the current text block so
      // container spacing appears after the element's content (on the last child),
      // not on the first child via the empty-block merge in startNewTextBlock.
      if (self->currentTextBlock) {
        const auto style = self->currentTextBlock->getBlockStyle();
        self->currentTextBlock->setBlockStyle(style.addBottom(self->blockStyleStack.back()));
      }
      const bool breakAfter = self->blockStyleStack.back().pageBreakAfter;
      self->blockStyleStack.pop_back();
      // Start a new text block with the parent style to prevent subsequent bare text
      // from inheriting the closed block style (e.g. alignment or margins).
      // Vertical margins and paddings are stripped
      // An element that closed empty must not pass its ::first-line style to the next one.
      if (self->currentTextBlock && self->currentTextBlock->isEmpty()) {
        self->currentTextBlock->setFirstLineSmallCaps(false);
      }
      self->startNewTextBlock(self->blockStyleStack.back().withoutTop().withoutBottom());
      self->updateEffectiveInlineStyle();
      if (!self->boxScopes.empty() && self->boxScopes.back().depth == self->depth) self->closeBoxScope();
      // Set after the closing element's own text was laid out above.
      if (breakAfter) self->pendingPageBreak = true;
    }

    // </li> closes: if the bullet never got inline text (empty <li> or <li> with only
    // block children that were flushed), clear the flag so the next sibling doesn't
    // merge into this block.
    if (strcmp(name, "li") == 0) {
      self->listItemBulletOnly = false;
    }
  }

  // </ul> or </ol> closes: pop its list context so a following sibling list at the
  // same nesting level starts its own counter/style instead of inheriting this one's.
  // Guarded by depth (not just tag name + non-empty stack): a display:none <ul>/<ol>
  // returns early in startElement without ever pushing a context (see the
  // hasDisplay()/CssDisplay::None branch above), so its closing tag must not pop
  // the *parent* list's context out from under still-unprocessed siblings.
  if ((strcmp(name, "ul") == 0 || strcmp(name, "ol") == 0) && !self->listStack.empty() &&
      self->listStack.back().depth == self->depth) {
    self->listStack.pop_back();
  }
  if (strcmp(name, "html") == 0) {
    self->htmlEnded_ = true;
  }
}

ChapterHtmlSlimParser::~ChapterHtmlSlimParser() { abortParse(); }

bool ChapterHtmlSlimParser::detectBodyFont() {
  // The bounded ancestor/usage tables exceed the task's small stack budget.
  auto probe = makeUniqueNoThrow<BodyFontProbe>(*cssParser);
  if (!probe) {
    LOG_ERR("EHP", "OOM: body font probe");
    return false;
  }
  probe->attach(xmlParser_);
  size_t consumed = 0;
  while (parseFile_.available() > 0 && consumed < BODY_FONT_SCAN_BYTES) {
    void* const buffer = XML_GetBuffer(xmlParser_, PARSE_BUFFER_SIZE);
    if (!buffer) {
      LOG_ERR("EHP", "OOM: body font scan buffer");
      return false;
    }
    const size_t length = parseFile_.read(buffer, PARSE_BUFFER_SIZE);
    if (length == 0) {
      LOG_ERR("EHP", "Body font scan read failed");
      return false;
    }
    consumed += length;
    if (XML_ParseBuffer(xmlParser_, static_cast<int>(length), parseFile_.available() == 0) == XML_STATUS_ERROR) {
      // The layout pass reports malformed XML and handles tolerated trailing data.
      break;
    }
    delay(1);
  }
  bodyFontFamily = probe->family();
  LOG_DBG("EHP", "Body font %08x from %u bytes (probe %u bytes)", static_cast<unsigned>(bodyFontFamily),
          static_cast<unsigned>(consumed), static_cast<unsigned>(sizeof(BodyFontProbe)));
  if (!XML_ParserReset(xmlParser_, nullptr) || !parseFile_.seek(0)) {
    LOG_ERR("EHP", "Failed to rewind after body font scan");
    return false;
  }
  bodyFontDetected = true;
  return true;
}

bool ChapterHtmlSlimParser::beginParse() {
  stopRequested = false;
  htmlEnded_ = false;
  bodyFontFamily = 0;
  bodyFontDetected = false;
  // Initialize block style stack with a root entry representing "no ancestor block elements".
  // The user's paragraph alignment is set as the default so child elements without explicit
  // text-align inherit it correctly through getCombinedBlockStyle.
  BlockStyle rootBlockStyle;
  rootBlockStyle.alignment = (this->paragraphAlignment == static_cast<uint8_t>(CssTextAlign::None))
                                 ? CssTextAlign::Justify
                                 : static_cast<CssTextAlign>(this->paragraphAlignment);
  blockStyleStack.clear();
  blockStyleStack.reserve(8);
  blockStyleStack.push_back(rootBlockStyle);
  boxScopes.clear();
  boxScopes.reserve(MAX_BOX_SCOPES);
  dropCap = DropCapState{};

  listStack.clear();
  listStack.reserve(4);
  tableDepth = 0;
  insideTableCell = false;
  tableRowStacked = false;
  tableRowsSpannedRemaining = 0;
  tableRowTextBytes = 0;
  tableRowCells.clear();
  for (auto& lines : tableCellLines) {
    lines.clear();
  }
  tableLineVisibleOffsets.clear();

  auto paragraphAlignmentBlockStyle = BlockStyle();
  paragraphAlignmentBlockStyle.textAlignDefined = true;
  const auto align = rootBlockStyle.alignment;
  paragraphAlignmentBlockStyle.alignment = align;
  startNewTextBlock(paragraphAlignmentBlockStyle);

  xmlParser_ = XML_ParserCreate(nullptr);
  if (!xmlParser_) {
    LOG_ERR("EHP", "Couldn't allocate memory for parser");
    return false;
  }

  if (!Storage.openFileForRead("EHP", filepath, parseFile_)) {
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
    return false;
  }

  // Get file size to decide whether to show indexing popup.
  if (popupFn && parseFile_.size() >= MIN_SIZE_FOR_POPUP) {
    popupFn();
  }

  if (publisherFonts == PublisherFonts::Accents && embeddedStyle && cssParser && !detectBodyFont()) {
    abortParse();
    return false;
  }

  // Handle HTML entities (like &nbsp;) that aren't in XML spec or DTD.
  XML_SetDefaultHandlerExpand(xmlParser_, defaultHandlerExpand);
  XML_SetUserData(xmlParser_, this);
  XML_SetElementHandler(xmlParser_, startElement, endElement);
  XML_SetCharacterDataHandler(xmlParser_, characterData);

  parseStartTime_ = millis();
  return true;
}

ChapterHtmlSlimParser::ParseStatus ChapterHtmlSlimParser::parseStep() {
  if (stopRequested) return ParseStatus::Error;
  // Layout OOM latched during the previous buffer's callbacks: fail the build
  // instead of emitting pages with silently missing text.
  if (layoutOom || (currentTextBlock && currentTextBlock->hadDroppedWords())) {
    LOG_ERR("EHP", "Text layout dropped content (OOM); failing section build");
    return ParseStatus::Error;
  }

  void* const buf = XML_GetBuffer(xmlParser_, PARSE_BUFFER_SIZE);
  if (!buf) {
    LOG_ERR("EHP", "Couldn't allocate memory for buffer");
    return ParseStatus::Error;
  }

  const size_t len = parseFile_.read(buf, PARSE_BUFFER_SIZE);

  if (len == 0 && parseFile_.available() > 0) {
    LOG_ERR("EHP", "File read error");
    return ParseStatus::Error;
  }

  const int done = parseFile_.available() == 0;

  if (XML_ParseBuffer(xmlParser_, static_cast<int>(len), done) == XML_STATUS_ERROR) {
    if (stopRequested) return ParseStatus::Error;
    if (htmlEnded_) {
      LOG_DBG("EHP", "Ignoring trailing data after </html>: %s", XML_ErrorString(XML_GetErrorCode(xmlParser_)));
      return ParseStatus::Done;
    }
    LOG_ERR("EHP", "Parse error at line %lu:\n%s", XML_GetCurrentLineNumber(xmlParser_),
            XML_ErrorString(XML_GetErrorCode(xmlParser_)));
    return ParseStatus::Error;
  }

  return done ? ParseStatus::Done : ParseStatus::More;
}

void ChapterHtmlSlimParser::abortParse() {
  if (xmlParser_) {
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
  }
  // Only close the file if it was successfully opened in beginParse()
  if (parseFile_.isOpen()) {
    parseFile_.close();
  }
}

void ChapterHtmlSlimParser::requestStop() {
  if (stopRequested) return;
  stopRequested = true;
  if (xmlParser_) XML_StopParser(xmlParser_, XML_FALSE);
}

bool ChapterHtmlSlimParser::finishParse() {
  if (stopRequested) return false;
  // Same check as parseStep(): drops in the final buffer would otherwise slip
  // through because Done is returned before the next step's check runs.
  if (layoutOom || (currentTextBlock && currentTextBlock->hadDroppedWords())) {
    LOG_ERR("EHP", "Text layout dropped content (OOM); failing section build");
    return false;
  }

  if (xmlParser_) {
    LOG_DBG("EHP", "Time to parse and build pages: %lu ms", millis() - parseStartTime_);
    destroyXmlParser(xmlParser_);
    xmlParser_ = nullptr;
  }
  parseFile_.close();

  // Process last page if there is still text
  if (currentTextBlock) {
    makePages();
    if (stopRequested) return false;
    // Re-check: makePages() latches layoutOom for lines dropped DURING this
    // final layout, which the entry check above cannot have seen.
    if (layoutOom) {
      LOG_ERR("EHP", "Text layout dropped content (OOM); failing section build");
      return false;
    }
    if (!pendingAnchorId.empty()) {
      anchorData.push_back({std::move(pendingAnchorId), static_cast<uint16_t>(completedPageCount)});
      pendingAnchorId.clear();
    }
    setCurrentPageVisibleOffset(visibleTextOffset);
    emitCurrentPage();
    completedPageCount++;
    currentPage.reset();
    currentTextBlock.reset();
  }

  return !stopRequested;
}

bool ChapterHtmlSlimParser::parseAndBuildPages() {
  if (!beginParse()) {
    return false;
  }
  for (;;) {
    const ParseStatus status = parseStep();
    if (status == ParseStatus::Error) {
      abortParse();
      return false;
    }
    if (status == ParseStatus::Done) {
      break;
    }
  }
  return finishParse();
}

void ChapterHtmlSlimParser::applyBlockFontScale(BlockStyle& blockStyle, const CssStyle& cssStyle,
                                                const char* tagName) const {
  float parentScale = blockStyleStack.empty() ? 1.0f : blockStyleStack.back().fontScale;
  for (const auto& entry : inlineStyleStack) {
    if (entry.hasFontScale) parentScale = entry.fontScaleRem ? entry.fontScale : parentScale * entry.fontScale;
  }
  float scale = parentScale;
  if (cssStyle.hasFontSize()) {
    scale = cssStyle.fontSize.unit == CssUnit::Rem ? cssStyle.fontSize.value : parentScale * cssStyle.fontSize.value;
  } else if (tagName[0] == 'h' && tagName[1] >= '1' && tagName[1] <= '6' && tagName[2] == '\0') {
    // Browser default heading sizes, h1..h6.
    static constexpr float HEADING_SCALES[] = {2.0f, 1.5f, 1.17f, 1.0f, 0.83f, 0.67f};
    scale = parentScale * HEADING_SCALES[tagName[1] - '1'];
  }
  blockStyle.fontScale = std::clamp(scale, 0.5f, 3.0f);
  blockStyle.fontScaleDefined = true;
}

int ChapterHtmlSlimParser::fontIdForScale(const float scale) const {
  const int variant = renderer.resolveFontVariant(fontId, scale);
  return variant != 0 ? variant : fontId;
}

int ChapterHtmlSlimParser::fontIdFor(const float scale, const uint32_t family) const {
  if (family != 0) {
    const int embedded = renderer.resolveFontFamily(family, scale);
    if (embedded != 0) return embedded;
  }
  return fontIdForScale(scale);
}

int ChapterHtmlSlimParser::prepareBlockFont(ParsedText& text, const float scale) {
  BlockStyle& blockStyle = text.getBlockStyle();
  const int layoutFontId = fontIdFor(scale, blockStyle.fontFamily);
  for (uint8_t slot = 1; slot < text.sizeSlotsInUse(); ++slot) {
    text.setSizeSlotFontId(slot, fontIdFor(text.sizeSlotScale(slot), text.sizeSlotFamily(slot)));
  }
  blockStyle.fontId = layoutFontId == fontId ? 0 : layoutFontId;
  return layoutFontId;
}

size_t ChapterHtmlSlimParser::linesToCarry(size_t& paragraphLines) const {
  paragraphLines = 0;
  if (layoutParagraph && !layoutParagraphHasDropCap) {
    if (paragraphLinesOnPage == 1) {
      paragraphLines = 1;  // the paragraph's first line would sit alone at the page bottom
    } else if (paragraphLinesOnPage >= 2 && layoutParagraph->linesAfterCurrentLine() == 0) {
      // The last line would open the next page alone; taking one line along must not
      // leave an orphan behind.
      paragraphLines = paragraphLinesOnPage >= 3 ? 1 : 2;
    }
  }
  // A heading moves too when none of what follows it would stay on this page.
  size_t carry = paragraphLines;
  if (keepWithNextLines > 0 && paragraphLines == paragraphLinesOnPage) carry += keepWithNextLines;
  if (canCarry(carry)) return carry;
  if (canCarry(paragraphLines)) return paragraphLines;
  paragraphLines = 0;
  return 0;
}

size_t ChapterHtmlSlimParser::keepWithNextCarry() const { return canCarry(keepWithNextLines) ? keepWithNextLines : 0; }

// Only the page's trailing text lines move, and never everything on the page.
bool ChapterHtmlSlimParser::canCarry(const size_t carry) const {
  if (carry == 0) return true;
  if (!currentPage || carry > recentLineCount || carry > MAX_CARRIED_LINES) return false;
  const auto& elements = currentPage->elements;
  if (elements.size() <= carry) return false;
  for (size_t i = 0; i < carry; ++i) {
    if (elements[elements.size() - 1 - i]->getTag() != TAG_PageLine) return false;
  }
  return true;
}

// Completes the page, moving its last `carry` lines (validated by canCarry) and their
// link areas to the top of the next page with their spacing intact.
void ChapterHtmlSlimParser::breakPageCarryingLines(const size_t carry, const size_t paragraphLines,
                                                   const uint32_t visibleOffset) {
  auto nextPage = makeUniqueNoThrow<Page>();
  if (!nextPage) {
    LOG_ERR("EHP", "OOM: Page (%zu bytes)", sizeof(Page));
    layoutOom = true;
    return;
  }
  std::unique_ptr<PageElement> carried[MAX_CARRIED_LINES];
  uint32_t carriedOffsets[MAX_CARRIED_LINES] = {};
  std::vector<PageLink> carriedLinks;
  int16_t carriedTop = 0;
  const int16_t carriedBottom = currentPageNextY;
  for (size_t i = 0; i < carry; ++i) {
    carried[carry - 1 - i] = std::move(currentPage->elements.back());
    currentPage->elements.pop_back();
    carriedOffsets[carry - 1 - i] = recentLineOffsets[recentLineCount - 1 - i];
  }
  if (carry > 0) {
    carriedTop = carried[0]->yPos;
    auto& links = currentPage->links;
    for (auto it = links.begin(); it != links.end();) {
      if (it->y + it->height > carriedTop) {
        if (carriedLinks.empty()) carriedLinks.reserve(links.size());
        carriedLinks.push_back(*it);
        it = links.erase(it);
      } else {
        ++it;
      }
    }
    auto& footnotes = currentPage->footnotes;
    for (auto it = footnotes.begin(); it != footnotes.end();) {
      const auto refersToNote = [&it](const PageLink& link) { return strcmp(link.href, it->href) == 0; };
      if (std::any_of(carriedLinks.begin(), carriedLinks.end(), refersToNote)) {
        if (nextPage->footnotes.empty()) nextPage->footnotes.reserve(footnotes.size());
        nextPage->addFootnote(it->number, it->href);
        if (std::none_of(links.begin(), links.end(), refersToNote)) {
          it = footnotes.erase(it);
          continue;
        }
      }
      ++it;
    }
  }

  setCurrentPageVisibleOffset(visibleOffset);
  emitCurrentPage();
  completedPageCount++;
  if (stopRequested) return;
  currentPage = std::move(nextPage);
  currentPageNextY = 0;
  currentPageVisibleOffsetSet = false;

  for (size_t i = 0; i < carry; ++i) {
    carried[i]->yPos = static_cast<int16_t>(carried[i]->yPos - carriedTop);
    setCurrentPageVisibleOffset(carriedOffsets[i]);
    currentPage->elements.push_back(std::move(carried[i]));
    recentLineOffsets[recentLineCount++] = carriedOffsets[i];
  }
  if (carry > 0) {
    currentPageNextY = static_cast<int16_t>(carriedBottom - carriedTop);
    noteContent(0, currentPageNextY);
  }
  for (const PageLink& link : carriedLinks) {
    currentPage->addLink(link.href, link.x, static_cast<int16_t>(link.y - carriedTop), link.width, link.height);
  }
  paragraphLinesOnPage = static_cast<uint8_t>(paragraphLines);
}

void ChapterHtmlSlimParser::addLineToPage(std::unique_ptr<TextBlock> line, const uint32_t visibleOffset) {
  if (stopRequested) return;
  const int lineFontId = line->blockFontId(fontId);
  const int rubyShift = line->getRubyShift(renderer.getFontAscenderSize(lineFontId));
  const int spacedHeight = renderer.getLineHeight(lineFontId, lineCompression);
  // Taller inline words push the shared baseline down.
  const int baseLineHeight = spacedHeight + line->extraAscent(renderer, fontId);
  const int lineHeight = baseLineHeight + rubyShift;
  // Spacing can be shorter than the font's own line height; fit and frame the full glyphs.
  const int contentHeight = lineHeight + std::max(0, renderer.getLineHeight(lineFontId) - spacedHeight);

  if (!currentPage) {
    currentPage.reset(new Page());
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }

  if (currentPageNextY + contentHeight > viewportHeight) {
    size_t paragraphLines = 0;
    const size_t carry = linesToCarry(paragraphLines);
    breakPageCarryingLines(carry, paragraphLines, visibleOffset);
    if (stopRequested) return;
  }
  setCurrentPageVisibleOffset(visibleOffset);

  // Track cumulative words to assign footnotes to the page containing their anchor
  wordsExtractedInBlock += line->wordCount();
  auto footnoteIt = pendingFootnotes.begin();
  while (footnoteIt != pendingFootnotes.end() && footnoteIt->first <= wordsExtractedInBlock) {
    currentPage->addFootnote(footnoteIt->second.number, footnoteIt->second.href);
    ++footnoteIt;
  }
  pendingFootnotes.erase(pendingFootnotes.begin(), footnoteIt);

  // Apply horizontal left inset (margin + padding) as x position offset
  const int16_t xOffset = line->getBlockStyle().leftInset();
  for (const auto& link : line->takeLinkSpans()) {
    if (!currentPage->addLink(link.href, static_cast<int16_t>(xOffset + link.x),
                              static_cast<int16_t>(currentPageNextY + rubyShift - link.topLift), link.width,
                              static_cast<int16_t>(baseLineHeight + link.topLift))) {
      LOG_DBG("EHP", "Dropped page link: %.48s", link.href);
    }
  }
  auto pageLine = makeUniqueNoThrow<PageLine>(std::move(line), xOffset, currentPageNextY);
  if (!pageLine) {
    LOG_ERR("EHP", "OOM: PageLine");
    return;
  }
  currentPage->elements.push_back(std::move(pageLine));
  noteContent(currentPageNextY, currentPageNextY + contentHeight);
  currentPageNextY += lineHeight;
  if (layoutParagraph && paragraphLinesOnPage < UINT8_MAX) paragraphLinesOnPage++;
  if (recentLineCount == MAX_CARRIED_LINES) {
    memmove(recentLineOffsets, recentLineOffsets + 1, sizeof(recentLineOffsets[0]) * (MAX_CARRIED_LINES - 1));
    recentLineCount--;
  }
  recentLineOffsets[recentLineCount++] = visibleOffset;
}

int ChapterHtmlSlimParser::verticalColumnWidth() const {
  // The cell the glyphs are drawn in is the full-width advance itself, unscaled: the line
  // spacing setting moves the columns apart, it does not stretch the characters.
  return std::max(1, renderer.getCjkCellWidth(fontId));
}

int ChapterHtmlSlimParser::verticalColumnSpacing() const { return verticalColumnSpacing(verticalColumnWidth()); }

int ChapterHtmlSlimParser::verticalColumnSpacing(const int width) const {
  const int pitch = static_cast<int>(width * VERTICAL_COLUMN_PITCH_EM * lineCompression + 0.5f);
  // A gap of at least one pixel even if a setting combination rounds the pitch down to the cell.
  return std::max(1, pitch - width);
}

int ChapterHtmlSlimParser::verticalRubyReserve() const { return verticalRubyReserve(verticalColumnWidth()); }

int ChapterHtmlSlimParser::verticalRubyReserve(const int columnWidth) const {
  // Ruby in vertical writing is set beside its column, to the right (JLREQ 3.3). The gap between
  // columns carries it for every column but the first, whose ruby lands outside the text area and
  // is clipped by the screen edge -- the readings on a page's first column simply went missing
  // (2026-09-11). TextBlock draws ruby in a half-width cell, so reserving exactly that keeps the
  // page's own right edge clear without taking a whole column's worth of width.
  // Only the part the reader's own right margin does not already cover. Reserving the full ruby
  // width inside the viewport cost a whole column: at 18 pt the ruby cell is 19 px and the page
  // held 9 columns up to a reserve of 18, so 19 dropped it to 8 -- an 11% loss of text per page
  // for one pixel (measured 2026-09-11, viewport 512, pitch 57).
  const int rubyWidth = columnWidth / 2;
  const int covered = rightMargin;
  return rubyWidth > covered ? rubyWidth - covered : 0;
}

uint16_t ChapterHtmlSlimParser::columnHeightFor(const BlockStyle& style) const {
  const int inset = style.topInset() + style.bottomInset();
  return inset < viewportHeight ? static_cast<uint16_t>(viewportHeight - inset) : viewportHeight;
}

// The column height of a block still being read: its element's bottom inset joins it on closing.
uint16_t ChapterHtmlSlimParser::openBlockColumnHeight() const {
  const BlockStyle& style = currentTextBlock->getBlockStyle();
  return columnHeightFor(blockStyleStack.empty() ? style : style.addBottom(blockStyleStack.back()));
}

void ChapterHtmlSlimParser::layoutCurrentColumns(const uint16_t columnHeight, const bool includeLastColumn) {
  const int layoutFontId = prepareBlockFont(*currentTextBlock, currentBlockScale());
  currentTextBlock->layoutVerticalColumns(
      renderer, layoutFontId, columnHeight,
      [this](std::unique_ptr<TextBlock> column, const uint32_t offset, const uint16_t width) {
        addColumnToPage(std::move(column), offset, width);
      },
      layoutFontId == fontId ? &verticalCellWidthMemo : nullptr, includeLastColumn, characterSpacing);
}

// The cursor (currentPageNextX) is where a body-width column's left edge goes. A column of
// another width keeps that column's right edge, moved by what its own size asks beyond (or
// below) the body's gap: its ruby hangs in the gap on its right.
void ChapterHtmlSlimParser::addColumnToPage(std::unique_ptr<TextBlock> column, const uint32_t visibleOffset,
                                            const int width) {
  // Column occupies one full-width cell plus the gap that carries the line-spacing setting.
  const int columnWidth = verticalColumnWidth();
  const int columnSpacing = verticalColumnSpacing();
#ifdef INPUT_DIAG
  // Reported once per build rather than per column: the values are constant for a chapter, and
  // the report needs them to reconcile a column count against the font and the margin setting.
  if (!verticalLayoutReported_) {
    verticalLayoutReported_ = true;
    InputDiag::noteVerticalLayout(static_cast<uint16_t>(columnWidth),
                                  static_cast<uint16_t>(columnWidth + columnSpacing),
                                  static_cast<uint16_t>(verticalRubyReserve()), viewportWidth, viewportHeight);
  }
#endif

  if (!currentPage) {
    currentPage.reset(new Page());
    currentPageVisibleOffsetSet = false;
  }

  // Re-anchor the cursor to the right margin whenever the page changed. Pages are also
  // started outside this function (TOC-anchor breaks, image blocks) and those paths only
  // reset the horizontal cursor, so the cursor value alone cannot tell us whether it still
  // belongs to the current page. Keying on the page index instead is immune to that, and to
  // a fresh Page landing on the address of the one just handed off.
  if (verticalCursorPageIndex != completedPageCount) {
    currentPageNextX = static_cast<int16_t>(viewportWidth - columnWidth - verticalRubyReserve());
    verticalCursorPageIndex = completedPageCount;
  }

  const auto columnLeft = [&]() {
    const bool firstOnPage = currentPageNextX == viewportWidth - columnWidth - verticalRubyReserve();
    const int shift = firstOnPage ? std::max(0, verticalRubyReserve(width) - verticalRubyReserve())
                                  : verticalColumnSpacing(width) - columnSpacing;
    const int left = currentPageNextX + columnWidth - shift - width;
    return firstOnPage ? std::max(0, left) : left;
  };

  // Columns advance right-to-left; a new page starts once a column would pass the left edge.
  if (columnLeft() < 0) {
    // The column's first character, carried from addVerticalToken, starts the next page.
    setCurrentPageVisibleOffset(visibleOffset);
    completeCurrentPage();
    if (stopRequested) return;
    currentPageNextX = static_cast<int16_t>(viewportWidth - columnWidth - verticalRubyReserve());
    verticalCursorPageIndex = completedPageCount;
  }
  setCurrentPageVisibleOffset(visibleOffset);
  const auto left = static_cast<int16_t>(columnLeft());

  wordsExtractedInBlock += column->wordCount();
  auto footnoteIt = pendingFootnotes.begin();
  while (footnoteIt != pendingFootnotes.end() && footnoteIt->first <= wordsExtractedInBlock) {
    currentPage->addFootnote(footnoteIt->second.number, footnoteIt->second.href);
    ++footnoteIt;
  }
  pendingFootnotes.erase(pendingFootnotes.begin(), footnoteIt);

  const int16_t yOffset = column->getBlockStyle().topInset();
  // Link spans run down the column (see layoutVerticalColumns); the rectangle is the column's
  // cell width across. Ruby beside the column is not part of the target.
  for (const auto& link : column->takeLinkSpans()) {
    if (!currentPage->addLink(link.href, left, static_cast<int16_t>(yOffset + link.x), static_cast<int16_t>(width),
                              link.width)) {
      LOG_DBG("EHP", "Dropped page link: %.48s", link.href);
    }
  }
  auto pageLine = makeUniqueNoThrow<PageLine>(std::move(column), left, yOffset);
  if (!pageLine) {
    LOG_ERR("EHP", "OOM: PageLine (column)");
    layoutOom = true;
    return;
  }
  currentPage->elements.push_back(std::move(pageLine));
  currentPageNextX = static_cast<int16_t>(left - columnSpacing - columnWidth);
}

void ChapterHtmlSlimParser::makePages(const bool includeLastLine, const bool paragraphEnd) {
  if (stopRequested) return;
  if (!currentTextBlock) {
    LOG_ERR("EHP", "!! No text block to make pages for !!");
    return;
  }

  // Latch before layout: startNewTextBlock() replaces the block right after
  // this returns, which would otherwise lose its dropped-words flag before
  // parseStep()/finishParse() get to check it.
  if (currentTextBlock->hadDroppedWords()) {
    layoutOom = true;
  }

  if (!currentPage) {
    currentPage.reset(new Page());
    currentPageNextY = 0;
    currentPageVisibleOffsetSet = false;
  }
  if (!currentTextBlock->isEmpty()) applyPendingPageBreak();
  if (stopRequested) return;

  const int lineHeight = renderer.getLineHeight(fontId, lineCompression);

  const BlockStyle& blockStyle = currentTextBlock->getBlockStyle();

  // Vertical (tategaki): lay the paragraph out as right-to-left columns. Block top/bottom
  // margins are a horizontal-flow concept; vertical advances by column width and adds a
  // half-cell inter-paragraph gap instead.
  if (isVertical) {
    layoutCurrentColumns(columnHeightFor(blockStyle), includeLastLine);
    if (currentTextBlock->hadDroppedWords()) {
      layoutOom = true;
    }
    if (!pendingFootnotes.empty() && currentPage) {
      for (const auto& [idx, fn] : pendingFootnotes) {
        currentPage->addFootnote(fn.number, fn.href);
      }
      pendingFootnotes.clear();
    }
    if (extraParagraphSpacing && includeLastLine) {
      currentPageNextX -= static_cast<int16_t>(lineHeight / 2);
    }
    return;
  }

  layoutCurrentBlock(includeLastLine);
  if (stopRequested) return;
  if (includeLastLine) {
    // A heading's lines on this page wait to move with what follows it.
    keepWithNextLines =
        blockStyle.keepWithNext
            ? static_cast<uint8_t>(std::min<size_t>(MAX_CARRIED_LINES, keepWithNextLines + paragraphLinesOnPage))
            : 0;
    paragraphLinesOnPage = 0;
    layoutParagraphHasDropCap = false;
  }

  // Latch again after layout: extractLine can drop a whole line (TextBlock
  // arena OOM) during the call above, after the pre-layout latch ran, and the
  // block is replaced right after this returns.
  if (currentTextBlock->hadDroppedWords()) {
    layoutOom = true;
  }

  // Trailing spacing and footnotes only apply when the block is finalized
  if (includeLastLine) {
    // Fallback: transfer any remaining pending footnotes to current page.
    // Normally addLineToPage handles this via word-index tracking, but this catches
    // edge cases where a footnote's word index equals the exact block size.
    if (!pendingFootnotes.empty() && currentPage) {
      for (const auto& [idx, fn] : pendingFootnotes) {
        currentPage->addFootnote(fn.number, fn.href);
      }
      pendingFootnotes.clear();
    }

    if (!paragraphEnd) return;

    // Apply bottom spacing after the paragraph (stored in pixels)
    if (blockStyle.marginBottom > 0) {
      currentPageNextY += blockStyle.marginBottom;
    }
    if (blockStyle.paddingBottom > 0) {
      currentPageNextY += blockStyle.paddingBottom;
    }

    // Extra paragraph spacing if enabled (default behavior)
    if (extraParagraphSpacing) {
      currentPageNextY += lineHeight / 2;
    }
  }
}
