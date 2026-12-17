// The keys of the tab switcher (Recent Tab held), apart from the window. Core code, header only.
//
// Recent Tab pressed with a modifier held (Ctrl+Tab) starts a switch: the selection goes to
// the tab shown before (Shift: to the oldest). While the modifier stays down, Tab and Shift+Tab
// (the arrows too) move the selection, Enter switches, Escape cancels; releasing the modifier
// switches. A key that arrives without the modifier means its release was missed (the window
// lost it): that switches too, and the key goes on.
#pragma once

#include <cstddef>
#include <cstdint>

#include "platform_gui/input.h"

namespace kt::app {

struct TabSwitch {
    bool active = false;
    uint16_t held = 0;       // the chord's modifiers (ctrl, alt, super); their release switches
    std::size_t count = 0;   // tabs in the order, the current one first
    std::size_t selected = 0;

    // The modifiers that hold a switch open.
    static constexpr uint16_t kHoldMods = platform::mod_ctrl | platform::mod_alt | platform::mod_super;

    // Starts a switch over `count` tabs; false (nothing starts) without a held modifier or
    // without another tab.
    bool begin(uint16_t mods, std::size_t n) {
        const uint16_t h = mods & kHoldMods;
        if (!h || n < 2) return false;
        active = true;
        held = h;
        count = n;
        selected = (mods & platform::mod_shift) ? n - 1 : 1;
        return true;
    }

    void step(int d) {
        if (count == 0) return;
        const auto n = static_cast<std::ptrdiff_t>(count);
        selected = static_cast<std::size_t>(((static_cast<std::ptrdiff_t>(selected) + d) % n + n) % n);
    }

    enum class Act : uint8_t {
        Consumed,     // the switcher took the key, nothing else happens
        Moved,        // the selection moved
        Switch,       // switch to `selected` now; the key is taken
        SwitchPass,   // switch to `selected` now; the key goes on (its modifier was released unseen)
        Cancel,       // close without switching
    };

    Act key(const platform::KeyEvent& k) {
        using platform::Key;
        if ((k.mods & held) == 0) {
            active = false;
            return k.action == platform::KeyAction::release ? Act::Switch : Act::SwitchPass;
        }
        if (k.action == platform::KeyAction::release) return Act::Consumed;
        switch (k.key) {
            case Key::tab: step((k.mods & platform::mod_shift) ? -1 : 1); return Act::Moved;
            case Key::left:
            case Key::up: step(-1); return Act::Moved;
            case Key::right:
            case Key::down: step(1); return Act::Moved;
            case Key::escape: active = false; return Act::Cancel;
            case Key::enter:
            case Key::kp_enter: active = false; return Act::Switch;
            default: return Act::Consumed;
        }
    }
};

}  // namespace kt::app
