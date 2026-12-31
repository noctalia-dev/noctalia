#include "core/input/key_chord.h"
#include "core/input/key_modifiers.h"
#include "tests/test_check.h"

#include <cstdint>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

namespace {

  KeyChord digitChord(std::uint32_t digit) { return KeyChord{.sym = XKB_KEY_0 + digit, .modifiers = 0}; }

  KeyChord numpadDigitChord(std::uint32_t digit) { return KeyChord{.sym = XKB_KEY_KP_0 + digit, .modifiers = 0}; }

  xkb_keysym_t keypadSym(xkb_state* state, std::uint32_t evdevKey) {
    return xkb_state_key_get_one_sym(state, static_cast<xkb_keycode_t>(evdevKey + 8));
  }

} // namespace

int main() {
  TEST_CHECK(keyChordDisplayLabel(digitChord(1)) == "1");
  TEST_CHECK(keyChordDisplayLabel(numpadDigitChord(1)) == "1");

  for (std::uint32_t digit = 0; digit <= 9; ++digit) {
    const KeyChord row = digitChord(digit);
    const KeyChord pad = numpadDigitChord(digit);
    TEST_CHECK(keyChordDisplayLabel(row) == keyChordDisplayLabel(pad));
    TEST_CHECK(keyChordMatches(row, row.sym, 0));
    TEST_CHECK(keyChordMatches(row, pad.sym, 0));
    TEST_CHECK(keyChordMatches(pad, pad.sym, 0));
    TEST_CHECK(keyChordMatches(pad, row.sym, 0));
    TEST_CHECK(!keyChordMatches(row, digitChord((digit + 1) % 10).sym, 0));
    TEST_CHECK(!keyChordMatches(row, numpadDigitChord((digit + 1) % 10).sym, 0));

    const KeyChord ctrlRow{.sym = row.sym, .modifiers = KeyMod::Ctrl};
    TEST_CHECK(keyChordMatches(ctrlRow, pad.sym, KeyMod::Ctrl));
    TEST_CHECK(!keyChordMatches(ctrlRow, pad.sym, 0));
    TEST_CHECK(!keyChordMatches(row, pad.sym, KeyMod::Ctrl));

    for (int press = 0; press < 3; ++press) {
      TEST_CHECK(keyChordMatches(row, pad.sym, 0));
    }
  }

  const auto parsedRow = parseKeyChordSpec("1");
  const auto parsedPad = parseKeyChordSpec("KP_1");
  TEST_CHECK(parsedRow.has_value());
  TEST_CHECK(parsedPad.has_value());
  TEST_CHECK(parsedRow->sym == XKB_KEY_1);
  TEST_CHECK(parsedPad->sym == XKB_KEY_KP_1);
  TEST_CHECK(keyChordMatches(*parsedRow, XKB_KEY_KP_1, 0));
  TEST_CHECK(keyChordMatches(*parsedPad, XKB_KEY_1, 0));
  TEST_CHECK(keyChordToString(*parsedPad) == "KP_1");

  TEST_CHECK(!keyChordMatches(KeyChord{.sym = XKB_KEY_Return}, XKB_KEY_KP_Enter, 0));
  TEST_CHECK(!keyChordMatches(digitChord(1), XKB_KEY_KP_End, 0));
  TEST_CHECK(!keyChordMatches(digitChord(1), XKB_KEY_KP_Left, 0));
  TEST_CHECK(!keyChordMatches(digitChord(2), XKB_KEY_KP_Down, 0));
  TEST_CHECK(!keyChordMatches(digitChord(0), XKB_KEY_KP_Insert, 0));
  TEST_CHECK(!keyChordMatches(digitChord(5), XKB_KEY_KP_Begin, 0));

  xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  TEST_CHECK(context != nullptr);
  const xkb_rule_names names{
      .rules = nullptr, .model = "pc105", .layout = "us", .variant = nullptr, .options = nullptr
  };
  xkb_keymap* keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  TEST_CHECK(keymap != nullptr);
  xkb_state* state = xkb_state_new(keymap);
  TEST_CHECK(state != nullptr);

  constexpr std::uint32_t kKeypadKeys[] = {
      KEY_KP0, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9,
  };

  for (std::uint32_t digit = 0; digit <= 9; ++digit) {
    const xkb_keysym_t unlocked = keypadSym(state, kKeypadKeys[digit]);
    TEST_CHECK(unlocked != XKB_KEY_KP_0 + digit);
    TEST_CHECK(!keyChordMatches(digitChord(digit), unlocked, 0));
  }

  const xkb_mod_index_t numLock = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_NUM);
  TEST_CHECK(numLock != XKB_MOD_INVALID);
  xkb_state_update_mask(state, 0, 0, 1U << numLock, 0, 0, 0);

  for (std::uint32_t digit = 0; digit <= 9; ++digit) {
    const xkb_keysym_t locked = keypadSym(state, kKeypadKeys[digit]);
    TEST_CHECK(locked == XKB_KEY_KP_0 + digit);
    TEST_CHECK(keyChordMatches(digitChord(digit), locked, 0));
    TEST_CHECK(keyChordMatches(numpadDigitChord(digit), locked, 0));
  }

  xkb_state_unref(state);
  xkb_keymap_unref(keymap);
  xkb_context_unref(context);
  return 0;
}
