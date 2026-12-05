#include "workspace/window_frame.h"

namespace kt::ws {

WsResult<void> record_window_placement(Workspace& ws, WindowId id, const WindowPlacementNow& now) {
    const WindowState* w = ws.window(id);
    if (!w) return ws_error(WsErrc::NotFound, "no such window");
    if (now.minimized) return {};
    const bool normal = !now.maximized && !now.fullscreen && now.rect.w > 0 && now.rect.h > 0;
    const RectDip frame = normal ? now.rect : w->frame;
    return ws.update_window_frame(id, frame, w->monitor_key, normal ? now.scale : w->monitor_scale, now.maximized,
                                  now.fullscreen);
}

StartPlacement start_placement(const WindowState* w, double min_w, double min_h) {
    StartPlacement s;
    if (!w) return s;
    if (w->frame.w >= min_w && w->frame.h >= min_h) s.rect = w->frame;
    s.maximized = w->maximized;
    s.fullscreen = w->fullscreen;
    return s;
}

}  // namespace kt::ws
