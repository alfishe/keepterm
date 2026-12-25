// libxkbcommon loaded with dlopen (the Wayland keyboard: keymaps, layouts, compose).
#pragma once

#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include <string>

namespace kt::platform::xkb {

// X(name, required)
#define KT_XKB_FUNCS(X)                                                                          \
    X(xkb_context_new, true) X(xkb_context_unref, true) X(xkb_context_set_log_level, true)      \
    X(xkb_keymap_new_from_string, true)                                                          \
    X(xkb_keymap_unref, true) X(xkb_keymap_num_layouts, true) X(xkb_keymap_key_get_syms_by_level, true) \
    X(xkb_keymap_key_repeats, true) X(xkb_keymap_mod_get_index, true) X(xkb_state_new, true)     \
    X(xkb_state_unref, true) X(xkb_state_update_mask, true) X(xkb_state_key_get_one_sym, true)   \
    X(xkb_state_key_get_utf8, true) X(xkb_state_key_get_layout, true)                            \
    X(xkb_state_mod_index_is_active, true) X(xkb_keysym_to_utf32, true)                         \
    X(xkb_compose_table_new_from_locale, false) X(xkb_compose_table_unref, false)                \
    X(xkb_compose_state_new, false) X(xkb_compose_state_unref, false)                            \
    X(xkb_compose_state_feed, false) X(xkb_compose_state_reset, false)                           \
    X(xkb_compose_state_get_status, false) X(xkb_compose_state_get_utf8, false)

struct Api {
#define KT_XKB_DECL(name, required) decltype(&::name) name = nullptr;
    KT_XKB_FUNCS(KT_XKB_DECL)
#undef KT_XKB_DECL
    bool has_compose() const {
        return xkb_compose_table_new_from_locale && xkb_compose_table_unref && xkb_compose_state_new &&
               xkb_compose_state_unref && xkb_compose_state_feed && xkb_compose_state_reset &&
               xkb_compose_state_get_status && xkb_compose_state_get_utf8;
    }
};

// Loads libxkbcommon.so.0 once. Null when it or a required symbol is missing; `why` says which.
const Api* api(std::string* why = nullptr);

}  // namespace kt::platform::xkb
