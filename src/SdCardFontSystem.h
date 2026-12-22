#pragma once

#include <Epub/blocks/TextBlock.h>
#include <HalStorage.h>  // HalFile (kept open for streamed TTFs)
#include <SdCardFontManager.h>
#include <SdCardFontRegistry.h>
#include <VectorFontSupport.h>

#if CROSSPOINT_VECTOR_FONTS
#include <FontPsram.h>  // PsramVector for resident TTF bytes
#endif

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GfxRenderer;
class EpdFontFamily;
class TtfEpdFont;

/// Facade that owns the SD card font registry, manager, and resolver logic.
/// Hides implementation details behind a single begin() + ensureLoaded() API.
class SdCardFontSystem {
 public:
  // Constructor and destructor are out-of-line (defined in the .cpp where
  // TtfEpdFont is a complete type) so the std::unique_ptr<TtfEpdFont> member
  // can be constructed/destroyed with only a forward declaration visible here.
  SdCardFontSystem();
  ~SdCardFontSystem();
  SdCardFontSystem(const SdCardFontSystem&) = delete;
  SdCardFontSystem& operator=(const SdCardFontSystem&) = delete;
  /// Discover SD card fonts and load user's saved selection. Call once during setup.
  void begin(GfxRenderer& renderer, const EpdFontFamily& small, const EpdFontFamily& ui10, const EpdFontFamily& ui12);

  /// Ensure the correct SD font family is loaded for the current settings.
  /// Call before entering the reader or after settings change.
  /// The caller holds RenderLock after startup.
  /// Also re-discovers if the registry has been marked dirty (e.g. by web upload).
  /// Settings previews can defer retries so the displayed family list stays stable.
  /// forceReload: reload even when the same family and size are resident -- the
  /// flash copy was just written or switched off, so the read source changed.
  void ensureLoaded(GfxRenderer& renderer, bool retryUnavailable = true, bool forceReload = false);

  static bool supportsUiFont(const SdCardFontFamilyInfo& family);

  /// Bind the UI font to an installed family or the built-ins (empty name).
  /// Returns false on failure, with the built-ins restored. The caller holds
  /// RenderLock after startup.
  bool applyUiFont(GfxRenderer& renderer, const char* name);
  const char* activeUiFontName() const;
#if CROSSPOINT_VECTOR_FONTS
  bool uiTtfFailed() const { return uiTtfFailed_.load(std::memory_order_relaxed); }
  void recoverUiFont(GfxRenderer& renderer);
#endif

  /// Release SD font handles and restore built-ins before storage leaves firmware control.
  /// The caller holds RenderLock.
  void releaseForStorage(GfxRenderer& renderer);

  /// The file the flash copy must hold for the selected family and size (see
  /// SdCardFontManager::cacheCandidate), or nullptr when a built-in family is
  /// selected or nothing of this size fits the slot. pathOut receives the file's path
  /// (SdCardFontFamilyInfo::PATH_BUFFER_SIZE bytes).
  const SdCardFontFileInfo* cacheCandidate(char* pathOut, size_t pathSize, uint8_t* scaleNum = nullptr,
                                           uint8_t* scaleDen = nullptr) const;
  /// True when the flash copy is switched on in settings but the slot does not
  /// hold the candidate file (never built, another size, or wiped by a firmware
  /// update): the reader falls back to the card until it is rebuilt.
  bool cacheRebuildNeeded() const;
  /// True when the battery is too low to start a copy into flash (a copy takes about a
  /// minute of continuous SD reads and flash writes and must not be cut by a dead battery).
  /// USB power lifts the limit. When true, callers switch the setting off and read from the card.
  static bool copyBlockedByBattery();
  static constexpr uint16_t COPY_MIN_BATTERY_PERCENT = 20;
  /// True when the resident reader font reads from the flash copy.
  bool readerFontFromFlash() const { return manager_.readerFontFromFlash(); }

  /// Resolve an SD card font ID from family name + reader point size.
  /// Returns 0 if not found. Used by CrossPointSettings::getReaderFontId().
  int resolveFontId(const char* familyName, uint8_t pointSize) const;

  const SdCardFontRegistry& registry() const { return registry_; }

  /// Mark the registry as needing re-discovery.
  /// Thread-safe: can be called from the web server task.
  void markRegistryDirty() { registryDirty_.store(true, std::memory_order_release); }

  /// Show the UI in the saved language (SETTINGS.language) when the loaded
  /// fonts can draw its letters. When neither the built-in UI fonts nor the
  /// reader family can, load an SD family that can for the UI sizes. If none
  /// on the card can, show English and keep the saved choice, so the screens
  /// stay readable after the font is removed. Main task, under a RenderLock
  /// when a render may be running. Called by begin() and ensureLoaded().
  void applyUiLanguage(GfxRenderer& renderer);

  /// True when the UI shows English because no font can draw the saved language.
  bool uiLanguageUnavailable() const { return uiLanguageUnavailable_; }
  // The SD family loaded only for the UI language; empty when none is.
  const std::string& uiFamilyName() const { return uiFamily_; }

  /// When the reader uses a built-in font that cannot draw the saved language
  /// and an SD family was loaded for the UI instead, make that family the
  /// reader font too, so books in the language show text rather than boxes.
  /// Returns true when the reader font changed. Same task and lock rules as
  /// applyUiLanguage(); the caller saves the settings.
  bool adoptUiFamilyForReader(GfxRenderer& renderer);

  /// If the registry is dirty, re-scan the SD card now and clear the flag.
  /// Used by the web UI so uploaded/deleted fonts appear in the list
  /// without waiting for the reader activity to run ensureLoaded().
  void refreshIfDirty();

  /// Re-scan after an explicit font refresh, rearming transient retries.
  void refreshRegistry();

 private:
  bool loadUiCpfonts(const SdCardFontFamilyInfo& family, GfxRenderer& renderer);
  void restoreBuiltinUiFonts(GfxRenderer& renderer);
  void clearCpfontUiFallbacks(GfxRenderer& renderer);
  void handleMissingFamily() const;
  void ensureReaderFontLoaded(GfxRenderer& renderer, bool registryWasDirty, bool forceReload);

  // Load the first SD family that carries every letter in `letters` at all
  // UI sizes, and register it as the UI fallback. Skips the reader family.
  bool loadUiFamily(GfxRenderer& renderer, const char* letters);
  void unloadUiFamily(GfxRenderer& renderer);
  // Load the active SD family at the built-in UI point sizes and register each
  // as a size-matched script fallback for the corresponding UI font, so book
  // titles/list rows in scripts the built-ins lack (CJK, Greek, Cyrillic, ...)
  // render at the same size as the surrounding Latin UI text. No-op when no SD
  // family is loaded. Safe to call repeatedly (sizes already loaded are
  // reused).
  void setupUiFallbacks(GfxRenderer& renderer);

#if CROSSPOINT_VECTOR_FONTS
  // --- Vector (.ttf/.otf) font path (FreeInkFont via TtfEpdFont) -------------
  // Load/refresh the selected TTF family at the current reader size, register
  // it with the renderer, and track it so ensureSdCardFontReady() rebuilds its
  // glyph set per page. registryWasDirty forces a reload even if unchanged.
  void loadTtfFamily(const SdCardFontFamilyInfo& family, GfxRenderer& renderer, bool registryWasDirty,
                     bool setupFallbacks = true);
  // Unregister + free the active TTF font (and its UI-size fallbacks), if any.
  void unloadTtf(GfxRenderer& renderer);
  // Register the loaded TTF at each built-in UI size as a script fallback, so UI
  // text (book titles, list rows, menus, status bar) in scripts the built-in
  // fonts lack renders in the chosen TTF. Mirrors setupUiFallbacks for .cpfont.
  void setupTtfUiFallbacks(GfxRenderer& renderer);
  void clearTtfUiFallbacks(GfxRenderer& renderer);
  // Style source arrays hold 4 entries: 0=regular (required), 1=bold,
  // 2=italic, 3=bold-italic. The reader and UI can share the same slot.
  struct TtfSource;
  // Open one style source file (resident if small, streamed if large).
  // Returns false on open/read failure.
  static bool openTtfSource(TtfSource& s, const std::string& path);
  // Open every style file the family ships. False if regular failed to open.
  bool openTtfFamilySources(const SdCardFontFamilyInfo& family, TtfSource* sources);
  // Register every present source with `font` (shared bytes / file handles).
  static void addTtfSources(TtfEpdFont& font, TtfSource* sources);
  // Close/free all style sources.
  void releaseTtfSources(TtfSource*& sources, const TtfSource* other);
  TtfSource* unusedTtfSources(const TtfSource* other);
  bool canShareTtfSources(const TtfSource* sources) const;
  // Load `family` at the three UI sizes and bind the UI font slots to it.
  bool loadUiTtf(const SdCardFontFamilyInfo& family, GfxRenderer& renderer);
  // Unbind and free the vector UI font, if one is loaded.
  void unloadUiTtf(GfxRenderer& renderer);
  // ReadFn for streamed sources: serves the PSRAM prefix cache first, SD after.
  static unsigned long prefixRead(void* ctx, unsigned long offset, unsigned char* buffer, unsigned long count);
#endif  // CROSSPOINT_VECTOR_FONTS

  // --- Sized variants of the reader font (CSS font-size, headings, drop caps) ---
  // Served to the renderer through FontVariantProvider. Variant ids derive from the
  // reader font id and point size, so ids cached in section files can be reloaded after
  // eviction or a reboot. Least recently used variants are evicted at the caps below.
  // enlarge: sizes above the largest installed file are drawn by scaling that file up.
  int resolveVariant(int fontId, float scale, bool enlarge);
  // For drawing: a page asks again for every word, so an id that failed is refused for a moment.
  bool loadVariant(int fontId);
  bool loadVariantNow(int fontId);
  bool loadCpfontVariant(const SdCardFontFamilyInfo& family, uint8_t pointSize, int fontId,
                         uint8_t sourcePointSize = 0);
  // A glyph's bitmap grows with the square of the scale, and past this strokes look soft.
  static constexpr uint8_t MAX_ENLARGE = 2;
  void unloadCpfonts(GfxRenderer& renderer);
  static int variantFontId(int readerFontId, uint8_t pointSize);

  struct CpfontVariant {
    int fontId;
    uint32_t lastUse;
  };
  static constexpr size_t MAX_CPFONT_VARIANTS = TextBlock::MAX_WORD_FONTS + 2;  // Inline, block, and drop-cap fonts.
  std::vector<CpfontVariant> cpfontVariants_;
  uint32_t variantClock_ = 0;
  struct FailedVariant {
    int fontId = 0;
    uint32_t at = 0;
    size_t largestBlock = 0;  // when it failed
  };
  static constexpr uint32_t VARIANT_RETRY_MS = 2000;
  FailedVariant failedVariants_[4] = {};
  uint8_t failedVariantNext_ = 0;
  const FailedVariant* recentFailure(int fontId) const;
  void noteFailure(int fontId);
  GfxRenderer* renderer_ = nullptr;

  SdCardFontRegistry registry_;
  SdCardFontManager manager_;
  SdCardFontManager uiCpfonts_;
  int cpfontUiIds_[3] = {};
  const EpdFontFamily* builtinUiFonts_[3] = {};
  char activeUiFontName_[SdCardFontRegistry::FAMILY_NAME_CAPACITY] = "";
  // UI sizes of an SD family loaded only to draw the UI language, when the
  // reader family can't. Empty uiFamily_ = none loaded.
  SdCardFontManager uiManager_{/*holdsReaderFont=*/false};
  std::string uiFamily_;
  int uiFontIds_[3] = {};  // parallel to kUiFontSizes
  // Registry generation and language of the last search that found no UI
  // family, so the card is not re-read on every call until either changes.
  uint32_t uiSearchFailedGeneration_ = 0;
  int uiSearchFailedLanguage_ = -1;
  bool uiLanguageUnavailable_ = false;
  std::atomic<bool> registryDirty_{false};

#if CROSSPOINT_VECTOR_FONTS
  void scanSavedFamilies(bool automaticRetry);
  bool readerFontUnavailable_ = false;
  bool uiFontRecoveryPending_ = false;
  // A successful scan must not rearm the other role's spent retry.
  bool readerFontRetrySpent_ = false;
  bool uiFontRetrySpent_ = false;
  std::atomic<bool> uiTtfFailed_{false};

  // One style source file. SMALL files are read fully into `bytes` (resident,
  // PSRAM when present); LARGE files stream from `file` (kept open) so a multi-MB
  // file never sits in RAM. All faces (reader + UI sizes) share these sources.
  struct TtfSource {
    // Resident form: the whole file. Streamed form: a PSRAM prefix cache of the
    // file head (cmap/loca/hmtx) — empty when PSRAM couldn't fund it.
    freeink::font::PsramVector<uint8_t> bytes;
    HalFile file;  // open handle (streamed form)
    bool streamed = false;
    unsigned long size = 0;
    bool present = false;
    std::atomic<bool>* uiReadFailed = nullptr;
  };

  // Sources outlive the FreeType faces that borrow them. The reader and UI
  // can each use a slot or share one slot when both use the same family.
  TtfSource sourceSlots_[2][4];
  // Zero for an unused slot or one missing a selected style.
  uint32_t sourceSlotGenerations_[2] = {};
  std::unique_ptr<TtfEpdFont> ttf_;
  TtfSource* ttfSources_ = nullptr;
  std::string ttfFamily_;     // loaded vector family name ("" = none)
  int ttfFontId_ = 0;         // renderer font id for ttf_ (0 = none)
  uint8_t ttfPointSize_ = 0;  // size ttf_ was built at
  // UI-size TTF fallbacks (share ttfSources_); parallel to their renderer font ids.
  std::vector<std::unique_ptr<TtfEpdFont>> ttfUi_;
  std::vector<int> ttfUiIds_;

  // Reader-font faces at other sizes (share ttfSources_).
  struct TtfVariant {
    int fontId;
    uint32_t lastUse;
    std::unique_ptr<TtfEpdFont> font;
  };
  static constexpr size_t MAX_TTF_VARIANTS = TextBlock::MAX_WORD_FONTS + 2;
  std::vector<TtfVariant> ttfVariants_;
  bool loadTtfVariant(uint8_t pointSize, int fontId);
  void clearTtfVariants(GfxRenderer& renderer);

  // UI and reader can share a current, complete source slot for the same family.
  // uiTtf_[0] owns the FreeType faces; the other two are sized variants of it.
  TtfSource* uiTtfSources_ = nullptr;
  std::unique_ptr<TtfEpdFont> uiTtf_[3];
#endif  // CROSSPOINT_VECTOR_FONTS
};

// Global SD card font system instance (defined in main.cpp).
extern SdCardFontSystem sdFontSystem;
