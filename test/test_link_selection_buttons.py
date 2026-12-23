"""Run with python3 test/test_link_selection_buttons.py (requires a host C++ compiler)."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "src/activities/reader/EpubReaderFootnoteSelectActivity.cpp").read_text()
# Compile the production cursor movement, from the end-of-list check to the end of loop().
body = source.split("  if (footnoteLinks.empty()) return;\n", 1)[1].split(
    "void EpubReaderFootnoteSelectActivity::drawLinkHighlight", 1
)[0]
# And the production mapping from screen directions and side-key swaps to physical keys.
mapping = (ROOT / "src/MappedInputManager.cpp").read_text()
start = mapping.index("bool MappedInputManager::areSidePageButtonsSwapped() const {")
mapping = mapping[start : mapping.index("bool MappedInputManager::mapButton(", start)]
harness = r"""
#include <cassert>
#include <cstdint>
#include <vector>
constexpr unsigned long WORD_REPEAT_START_MS = 500, WORD_REPEAT_INTERVAL_MS = 500;
unsigned long clockMs = 0;
unsigned long millis() { return clockMs; }
struct RenderLock {
  RenderLock() {}
  ~RenderLock() {}
};
struct {
  uint8_t frontButtonFollowOrientation = 0;
  uint8_t sideButtonFollowOrientation = 0;
} SETTINGS;
struct GfxRenderer {
  enum Orientation { Portrait, LandscapeClockwise, PortraitInverted, LandscapeCounterClockwise };
  Orientation orientation = Portrait;
  Orientation getOrientation() const { return orientation; }
};
struct MappedInputManager {
  enum class Button { Left, Right, Up, Down, ScreenLeft, ScreenRight, ScreenUp, ScreenDown };
  const GfxRenderer& renderer;
  // Physical keys only.
  unsigned pressed = 0, held = 0;
  unsigned long heldMs = 0;
  bool areSidePageButtonsSwapped() const;
  Button mapScreenDirection(Button button) const;
  bool wasPressed(Button b) const { return pressed & (1u << static_cast<int>(mapScreenDirection(b))); }
  bool isPressed(Button b) const { return held & (1u << static_cast<int>(mapScreenDirection(b))); }
  unsigned long getHeldTime() const { return heldMs; }
};
""" + mapping + r"""
using Button = MappedInputManager::Button;
struct Selector {
  bool verticalText;
  GfxRenderer renderer;
  MappedInputManager mappedInput{renderer};
  std::vector<int> footnoteLinks{0, 1, 2, 3};
  int selected = 0;
  bool cursorActive = true;
  unsigned long lastHorizontalMoveTime = 0;
  void requestUpdate() {}
  void loop() {
""" + body + r"""
};
void check(bool vertical, GfxRenderer::Orientation orientation) {
  Selector s{vertical, {orientation}};
  clockMs = 0;
  const auto physical = [&s](Button b) { return s.mappedInput.mapScreenDirection(b); };
  const auto press = [&](Button b) {
    s.mappedInput.pressed = 1u << static_cast<int>(physical(b));
    s.mappedInput.held = 0;
    s.mappedInput.heldMs = 0;
    s.loop();
    return s.selected;
  };
  // Columns run right to left, so the next link of a vertical page is to the left.
  const Button next = vertical ? Button::ScreenLeft : Button::ScreenRight;
  const Button prev = vertical ? Button::ScreenRight : Button::ScreenLeft;
  assert(press(prev) == 0);
  assert(press(next) == 1);
  assert(press(next) == 2);
  assert(press(next) == 3);
  assert(press(next) == 3);
  assert(press(prev) == 2);
  assert(press(prev) == 1);
  // Upright, the side keys of a vertical page go the way ReaderUtils::detectPageTurn() turns its
  // pages: Up is next, or Down when the side keys are swapped. Otherwise they are up and down.
  const bool upright = orientation == GfxRenderer::Portrait || orientation == GfxRenderer::PortraitInverted;
  const bool swapped = s.mappedInput.areSidePageButtonsSwapped();
  const bool columns = vertical && upright;
  const Button sideNext = !columns ? Button::ScreenDown : swapped ? Button::Down : Button::Up;
  const Button sidePrev = !columns ? Button::ScreenUp : swapped ? Button::Up : Button::Down;
  assert(press(sideNext) == 2);
  assert(press(sidePrev) == 1);
  // Holding repeats in the same direction.
  clockMs += 2000;
  s.mappedInput.pressed = 0;
  s.mappedInput.held = 1u << static_cast<int>(physical(next));
  s.mappedInput.heldMs = 600;
  s.loop();
  assert(s.selected == 2);
  s.loop();  // not again before the repeat interval has passed
  assert(s.selected == 2);
  clockMs += WORD_REPEAT_INTERVAL_MS;
  s.loop();
  assert(s.selected == 3);
  // With no cursor shown, the first press only brings it up.
  s.cursorActive = false;
  assert(press(prev) == 3 && s.cursorActive);
  assert(press(prev) == 2);
}
int main() {
  for (const bool vertical : {false, true})
    for (const uint8_t frontFollows : {0, 1})
      for (const uint8_t sideFollows : {0, 1})
        for (const auto orientation : {GfxRenderer::Portrait, GfxRenderer::LandscapeClockwise,
                                       GfxRenderer::PortraitInverted, GfxRenderer::LandscapeCounterClockwise}) {
          SETTINGS.frontButtonFollowOrientation = frontFollows;
          SETTINGS.sideButtonFollowOrientation = sideFollows;
          check(vertical, orientation);
        }
}
"""

with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / "links.cpp"
    binary = Path(directory) / "links"
    cpp.write_text(harness)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wno-missing-field-initializers", "-o", binary, cpp], check=True)
    subprocess.run([binary], check=True)
print("link selection buttons: OK")
