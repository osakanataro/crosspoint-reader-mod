#pragma once

#include <GfxRenderer.h>
#include <I18n.h>

#include "activities/UiListActivity.h"

class MappedInputManager;

/**
 * Activity for selecting UI language
 */
class LanguageSelectActivity final : public UiListActivity {
 public:
  explicit LanguageSelectActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);

  void onEnter() override;
  void onExit() override;

 private:
  int listCount() const override { return totalItems; }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  // Keeps the chosen language if a font now draws it; otherwise restores
  // previousLang, or English when that one cannot be drawn either.
  void keepLanguageOrRevert(uint8_t previousLang);
  // keepLanguageOrRevert's font choice alone: no lock, save or finish(); the caller holds the lock.
  void settleLanguage(uint8_t previousLang);
  const char* headerTitle() const override;

  // Only the languages compiled into this build (custom_i18n_builtin_langs), not the whole enum.
  constexpr static uint8_t totalItems = sizeof(SORTED_LANGUAGE_INDICES) / sizeof(SORTED_LANGUAGE_INDICES[0]);

  // Row storage: totalItems is a compile-time constant, so a fixed-capacity
  // array avoids any heap allocation for the row list. Built once in
  // onEnter() — activateIndex() finishes the activity immediately on
  // selection, so buildScreen() never needs to see a different "Selected"
  // row within one visit.
  freeink::ui::ListItem rowItems[totalItems]{};

  // The font prompt or download is open: a Home exit clears the stack without running the
  // result handlers, so onExit settles the language in their place.
  bool choicePending = false;
  uint8_t languageBeforeChoice = 0;
};
