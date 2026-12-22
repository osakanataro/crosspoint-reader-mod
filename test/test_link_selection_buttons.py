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
harness = r"""
#include <cassert>
#include <vector>
constexpr unsigned long WORD_REPEAT_START_MS = 500, WORD_REPEAT_INTERVAL_MS = 500;
unsigned long clockMs = 0;
unsigned long millis() { return clockMs; }
struct RenderLock {
  RenderLock() {}
  ~RenderLock() {}
};
struct MappedInputManager {
  enum class Button { ScreenLeft, ScreenRight, ScreenUp, ScreenDown };
  unsigned pressed = 0, held = 0;
  unsigned long heldMs = 0;
  bool wasPressed(Button b) const { return pressed & (1u << static_cast<int>(b)); }
  bool isPressed(Button b) const { return held & (1u << static_cast<int>(b)); }
  unsigned long getHeldTime() const { return heldMs; }
};
using Button = MappedInputManager::Button;
struct Selector {
  bool verticalText;
  MappedInputManager mappedInput;
  std::vector<int> footnoteLinks{0, 1, 2, 3};
  int selected = 0;
  bool cursorActive = true;
  unsigned long lastHorizontalMoveTime = 0;
  void requestUpdate() {}
  void loop() {
""" + body + r"""
};
int main() {
  for (const bool vertical : {false, true}) {
    Selector s{vertical};
    const auto press = [&s](Button b) {
      s.mappedInput = {1u << static_cast<int>(b), 0, 0};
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
    // Reading order runs downward either way.
    assert(press(Button::ScreenDown) == 2);
    assert(press(Button::ScreenUp) == 1);
    // Holding repeats in the same direction.
    clockMs += 2000;
    s.mappedInput = {0, 1u << static_cast<int>(next), 600};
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
}
"""

with tempfile.TemporaryDirectory() as directory:
    cpp = Path(directory) / "links.cpp"
    binary = Path(directory) / "links"
    cpp.write_text(harness)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wno-missing-field-initializers", "-o", binary, cpp], check=True)
    subprocess.run([binary], check=True)
print("link selection buttons: OK")
