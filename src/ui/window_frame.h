// The toolkit's window frame, for windows the window system draws no frame around (Wayland
// without xdg-decoration, i.e. GNOME; IWindow::client_decorations()) and for the borderless
// quick terminal: the window buttons, a plain title bar for secondary windows, and where a press
// moves or resizes the window.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "platform_gui/window.h"
#include "ui/widget.h"

namespace kt::ui {

class Label;

enum class WindowAction : uint8_t { minimize, maximize, close };

// Minimize, maximize and close, in that order (GNOME's layout), as a row.
std::unique_ptr<Widget> window_buttons(std::function<void(WindowAction)> act);

// A secondary window's title bar under client-side decorations: the title, centered, and the
// window buttons at the right. Its empty space moves the window.
class CsdBar final : public Widget {
public:
    static constexpr float kHeight = 38.0f;
    CsdBar(std::string title, std::function<void(WindowAction)> act);
    void set_title(std::string);
    bool is_caption(Vec2 local) const;
    void paint(PaintContext&) const override;

private:
    Label* title_ = nullptr;
    Widget* buttons_ = nullptr;
};

// Where a press on a frameless window moves or resizes it, in window DIPs: a `band` along the
// edges resizes (the corners over `corner`), the caption moves. `top_moves`: the top band moves
// instead of resizing (the quick terminal hangs from the top of the screen). `resizable`:
// false while maximized, fullscreen or tiled, where the edges belong to the content.
struct FrameHitOptions {
    float band = 6.0f;
    float corner = 12.0f;
    bool top_moves = false;
    bool resizable = true;
};
platform::HitArea frame_hit(platform::DipPoint p, platform::DipSize size, bool on_caption, const FrameHitOptions& = {});

// The resize cursor of a hit area; arrow for the others.
platform::CursorShape frame_cursor(platform::HitArea);

}  // namespace kt::ui
