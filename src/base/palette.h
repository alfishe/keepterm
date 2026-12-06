// The tag palette: the colors a project, a tab or a pane can carry. 32 fixed colors, the same in
// the dark and light themes: 8 hues in columns (red, orange, amber, green, teal, blue, violet,
// pink), 4 tones in rows (soft, light, strong, deep); index = tone * kColumns + hue.
//
// A color's key ("light-teal") is its text form in files, the CLI and the control channel; its
// name ("light teal") is what the UI shows.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace kt::palette {

inline constexpr int kColors = 32;
inline constexpr int kColumns = 8;
inline constexpr int kTones = kColors / kColumns;

inline constexpr std::array<std::uint32_t, kColors> kRgb = {
    // soft
    0xfca5a5, 0xfdba74, 0xfcd34d, 0x86efac, 0x5eead4, 0x93c5fd, 0xc4b5fd, 0xf9a8d4,
    // light
    0xf87171, 0xfb923c, 0xfbbf24, 0x4ade80, 0x2dd4bf, 0x60a5fa, 0xa78bfa, 0xf472b6,
    // strong
    0xdc2626, 0xea580c, 0xd97706, 0x16a34a, 0x0d9488, 0x2563eb, 0x7c3aed, 0xdb2777,
    // deep
    0x991b1b, 0x9a3412, 0x92400e, 0x166534, 0x115e59, 0x1e40af, 0x5b21b6, 0x9d174d,
};
inline constexpr std::array<std::string_view, kColumns> kHues = {"red",  "orange", "amber",  "green",
                                                                 "teal", "blue",   "violet", "pink"};
inline constexpr std::array<std::string_view, kTones> kToneNames = {"soft", "light", "strong", "deep"};

constexpr bool valid(int index) { return index >= 0 && index < kColors; }

// 0xRRGGBB; 0 for an index outside the palette.
constexpr std::uint32_t rgb(int index) { return valid(index) ? kRgb[static_cast<std::size_t>(index)] : 0; }

// "light-teal"; empty for an index outside the palette.
inline std::string key(int index) {
    if (!valid(index)) return {};
    return std::string(kToneNames[static_cast<std::size_t>(index / kColumns)]) + "-" +
           std::string(kHues[static_cast<std::size_t>(index % kColumns)]);
}

// "light teal"; empty for an index outside the palette.
inline std::string name(int index) {
    std::string k = key(index);
    if (const auto dash = k.find('-'); dash != std::string::npos) k[dash] = ' ';
    return k;
}

// The index of a key; also takes the name ("light teal"), the hue alone (its light tone: "teal")
// and "0".."31".
inline std::optional<int> from_key(std::string_view s) {
    for (int t = 0; t < kTones; ++t)
        for (int h = 0; h < kColumns; ++h) {
            const std::string_view tn = kToneNames[static_cast<std::size_t>(t)], hn = kHues[static_cast<std::size_t>(h)];
            if (s.size() == tn.size() + 1 + hn.size() && s.substr(0, tn.size()) == tn &&
                (s[tn.size()] == '-' || s[tn.size()] == ' ') && s.substr(tn.size() + 1) == hn)
                return t * kColumns + h;
        }
    for (int h = 0; h < kColumns; ++h)
        if (s == kHues[static_cast<std::size_t>(h)]) return kColumns + h;
    if (!s.empty() && s.size() <= 2) {
        int v = 0;
        for (const char c : s) {
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + (c - '0');
        }
        if (valid(v)) return v;
    }
    return std::nullopt;
}

}  // namespace kt::palette
