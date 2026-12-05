// A main window's frame between the platform and the model. Core code.
//
// The model keeps the last normal frame of a window (WindowState::frame) and whether it was
// maximized or full screen. The platform reports the window as it is now; a maximized, full
// screen or minimized window does not report its normal frame, so these keep the stored one.
// At the next start the window opens with the stored frame and state.
#pragma once

#include <optional>

#include "workspace/workspace.h"

namespace kt::ws {

// What the platform reports of a window now (DIPs, the platform's placement coordinates).
struct WindowPlacementNow {
    RectDip rect;
    double scale = 1.0;
    bool maximized = false;
    bool fullscreen = false;
    bool minimized = false;
};

// Stores `now` for window `id`: the frame when it is a normal one, the maximized and full
// screen flags always; a minimized window changes nothing. NotFound when the window is gone.
WsResult<void> record_window_placement(Workspace& ws, WindowId id, const WindowPlacementNow& now);

// How to create a window from its stored state: the stored frame when it is at least
// min_w x min_h DIPs (else none: the caller's default), and the stored flags.
struct StartPlacement {
    std::optional<RectDip> rect;
    bool maximized = false;
    bool fullscreen = false;
};
StartPlacement start_placement(const WindowState* w, double min_w, double min_h);

}  // namespace kt::ws
