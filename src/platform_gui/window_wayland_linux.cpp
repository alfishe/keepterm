// Wayland windows: xdg_toplevel on the top-level wl_surface (the render surface itself),
// server-side decorations when the compositor offers them, else the toolkit's
// title bar with xdg_toplevel.move / resize / show_window_menu from the hit test (GNOME),
// fractional scale through wp_viewport, frame pacing.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#include "base/log.h"
#include "platform_gui/wayland_internal_linux.h"

namespace kt::platform::wayland {

namespace {

// evdev button codes (linux/input-event-codes.h).
constexpr uint32_t kBtnLeft = 0x110, kBtnRight = 0x111, kBtnMiddle = 0x112, kBtnSide = 0x113, kBtnExtra = 0x114,
                   kBtnForward = 0x115, kBtnBack = 0x116;

WlWindow* W(void* d) { return static_cast<WlWindow*>(d); }

const wl_surface_listener kSurface = {
    [](void* d, wl_surface*, wl_output* o) { W(d)->on_surface_enter(o); },
    [](void* d, wl_surface*, wl_output* o) { W(d)->on_surface_leave(o); },
    [](void* d, wl_surface*, int32_t factor) { W(d)->on_preferred_buffer_scale(factor); },
    [](void*, wl_surface*, uint32_t) {},
};

const xdg_surface_listener kXdgSurface = {
    [](void* d, xdg_surface*, uint32_t serial) { W(d)->on_xdg_configure(serial); },
};

const xdg_toplevel_listener kToplevel = {
    [](void* d, xdg_toplevel*, int32_t w, int32_t h, wl_array* states) { W(d)->on_toplevel_configure(w, h, states); },
    [](void* d, xdg_toplevel*) { W(d)->on_toplevel_close(); },
    [](void*, xdg_toplevel*, int32_t, int32_t) {},
    [](void*, xdg_toplevel*, wl_array*) {},
};

const wp_fractional_scale_v1_listener kFractional = {
    [](void* d, wp_fractional_scale_v1*, uint32_t scale120) { W(d)->on_preferred_scale(static_cast<float>(scale120) / 120.0f); },
};

const zxdg_toplevel_decoration_v1_listener kDecoration = {
    [](void* d, zxdg_toplevel_decoration_v1*, uint32_t mode) { W(d)->on_decoration_mode(mode); },
};

const xdg_activation_token_v1_listener kToken = {
    [](void* d, xdg_activation_token_v1* t, const char* token) { W(d)->on_activation_token(t, token); },
};

MouseButton button_of(uint32_t b) {
    switch (b) {
        case kBtnLeft: return MouseButton::left;
        case kBtnRight: return MouseButton::right;
        case kBtnMiddle: return MouseButton::middle;
        case kBtnSide:
        case kBtnBack: return MouseButton::back;
        case kBtnExtra:
        case kBtnForward: return MouseButton::forward;
        default: return MouseButton::none;
    }
}

}  // namespace

WlWindow::WlWindow(WlPlatform& p, IWindowListener& l) : p_(p), l_(l) {}

WlWindow::~WlWindow() { destroy(false); }

Result<void> WlWindow::init(const WindowDesc& d) {
    quick_ = d.kind == WindowKind::quick_terminal;
    size_ = DipSize{d.placement.rect.w > 0 ? d.placement.rect.w : 800, d.placement.rect.h > 0 ? d.placement.rect.h : 500};
    min_ = DipSize{std::max(1.0f, d.min_size.w), std::max(1.0f, d.min_size.h)};
    size_.w = std::max(size_.w, min_.w);
    size_.h = std::max(size_.h, min_.h);
    restore_ = size_;

    surface_ = wl_compositor_create_surface(p_.compositor());
    if (!surface_) return make_error(Errc::os_error, "wl_compositor.create_surface failed");
    wl_surface_add_listener(surface_, &kSurface, this);
    p_.register_window(surface_, this);
    // Fractional scale needs the viewport (buffer scale 1, destination = logical size); the
    // viewport also takes any integer scale, so no buffer ever has to be a multiple of it.
    if (p_.viewporter()) viewport_ = wp_viewporter_get_viewport(p_.viewporter(), surface_);
    if (viewport_ && p_.fractional()) {
        fractional_ = wp_fractional_scale_manager_v1_get_fractional_scale(p_.fractional(), surface_);
        wp_fractional_scale_v1_add_listener(fractional_, &kFractional, this);
    }
    xdg_surface_ = xdg_wm_base_get_xdg_surface(p_.wm(), surface_);
    xdg_surface_add_listener(xdg_surface_, &kXdgSurface, this);
    toplevel_ = xdg_surface_get_toplevel(xdg_surface_);
    xdg_toplevel_add_listener(toplevel_, &kToplevel, this);
    xdg_toplevel_set_app_id(toplevel_, p_.app_id().c_str());
    set_title(d.title);
    xdg_toplevel_set_min_size(toplevel_, static_cast<int32_t>(std::ceil(min_.w)), static_cast<int32_t>(std::ceil(min_.h)));
    // Decorations: the compositor's frame where it draws one (KDE, wlroots); none for the
    // quick terminal; the toolkit's title bar otherwise (GNOME has no xdg-decoration).
    csd_ = !quick_;
    if (p_.decorations()) {
        decoration_ = zxdg_decoration_manager_v1_get_toplevel_decoration(p_.decorations(), toplevel_);
        zxdg_toplevel_decoration_v1_add_listener(decoration_, &kDecoration, this);
        zxdg_toplevel_decoration_v1_set_mode(decoration_, quick_ ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                                                 : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    if (!quick_ && d.placement.maximized) xdg_toplevel_set_maximized(toplevel_);
    if (!quick_ && d.placement.fullscreen) xdg_toplevel_set_fullscreen(toplevel_, nullptr);
    // Until the compositor tells (fractional scale, preferred buffer scale, the outputs the
    // surface enters), the largest output scale is the best guess.
    int32_t guess = 1;
    for (const Output* o : p_.outputs()) guess = std::max(guess, o->scale);
    scale_ = static_cast<float>(guess);
    px_ = detail::wl_buffer_size(size_, scale_);
    apply_viewport();
    // The initial commit without a buffer; the window maps with the first buffer after the
    // first configure.
    wl_surface_commit(surface_);
    if (!wait_configure()) return make_error(Errc::unavailable, "the compositor did not configure the window");
    created_ = true;
    return {};
}

bool WlWindow::wait_configure() {
    for (int i = 0; i < 8 && !configured_; ++i) {
        if (wl_display_roundtrip(p_.dpy()) < 0) {
            p_.check_connection();
            return false;
        }
    }
    return configured_;
}

void WlWindow::apply_viewport() {
    if (viewport_) {
        wp_viewport_set_destination(viewport_, std::max(1, static_cast<int32_t>(std::lround(size_.w))),
                                    std::max(1, static_cast<int32_t>(std::lround(size_.h))));
    } else if (p_.compositor_version() >= 3) {
        wl_surface_set_buffer_scale(surface_, std::max(1, static_cast<int32_t>(std::lround(scale_))));
    }
}

// ---------------------------------------------------------------- configure

void WlWindow::on_toplevel_configure(int32_t w, int32_t h, wl_array* states) {
    PendingConfigure pc;
    pc.w = w;
    pc.h = h;
    const auto* s = static_cast<const uint32_t*>(states->data);
    const size_t n = states->size / sizeof(uint32_t);
    for (size_t i = 0; i < n; ++i) {
        switch (s[i]) {
            case XDG_TOPLEVEL_STATE_MAXIMIZED: pc.maximized = true; break;
            case XDG_TOPLEVEL_STATE_FULLSCREEN: pc.fullscreen = true; break;
            case XDG_TOPLEVEL_STATE_RESIZING: pc.resizing = true; break;
            case XDG_TOPLEVEL_STATE_ACTIVATED: pc.activated = true; break;
            case XDG_TOPLEVEL_STATE_TILED_LEFT:
            case XDG_TOPLEVEL_STATE_TILED_RIGHT:
            case XDG_TOPLEVEL_STATE_TILED_TOP:
            case XDG_TOPLEVEL_STATE_TILED_BOTTOM: pc.tiled = true; break;
            case XDG_TOPLEVEL_STATE_SUSPENDED: pc.suspended = true; break;
            default: break;
        }
    }
    pending_ = pc;
}

void WlWindow::on_xdg_configure(uint32_t serial) {
    const PendingConfigure pc = pending_;
    struct { bool maximized, fullscreen, tiled; } const was{maximized_, fullscreen_, tiled_};
    const bool was_free = !maximized_ && !fullscreen_ && !tiled_;
    // The normal size comes back when the compositor leaves the choice to us again.
    if (was_free && (pc.maximized || pc.fullscreen || pc.tiled)) restore_ = size_;
    DipSize want = size_;
    if (pc.w <= 0 && pc.h <= 0 && !was_free && !pc.maximized && !pc.fullscreen && !pc.tiled) want = restore_;
    const DipSize s = detail::wl_configured_size(pc.w, pc.h, want, min_);
    maximized_ = pc.maximized;
    fullscreen_ = pc.fullscreen;
    tiled_ = pc.tiled;
    resizing_ = pc.resizing;
    xdg_surface_ack_configure(xdg_surface_, serial);
    if (hidden_) configured_hidden_ = true;
    const bool mapping = !configured_;   // the initial configure, or the first after show()
    configured_ = true;
    const bool resized = s.w != size_.w || s.h != size_.h;
    const bool state_changed = maximized_ != was.maximized || fullscreen_ != was.fullscreen || tiled_ != was.tiled;
    if (resized || mapping) {
        size_ = s;
        px_ = detail::wl_buffer_size(size_, scale_);
        apply_viewport();
        // The listener sizes its renderer from on_resized and asks for the frame itself, as on X11;
        // during create_window it reads client_size_px() instead.
        if (resized && created_) l_.on_resized(px_, size_);
    }
    if (pc.suspended != suspended_) {
        suspended_ = pc.suspended;
        update_occlusion();
    }
    // Maximized, fullscreen and tiled change what a client-side title bar shows (its buttons, its
    // edges): the contents must be drawn again. A configure that changes nothing (activation, a
    // repeated size) needs no frame; requesting one here drew every window twice after mapping.
    if (state_changed && !resized && !mapping) l_.on_expose();
}

void WlWindow::on_toplevel_close() { l_.on_close_requested(); }

void WlWindow::on_decoration_mode(uint32_t mode) {
    csd_ = !quick_ && mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
}

// ---------------------------------------------------------------- scale

void WlWindow::on_preferred_scale(float s) {
    fractional_scale_ = true;
    apply_scale(s);
}

void WlWindow::on_preferred_buffer_scale(int32_t factor) {
    if (fractional_scale_) return;
    preferred_int_scale_ = true;
    apply_scale(static_cast<float>(std::max(1, factor)));
}

void WlWindow::on_surface_enter(wl_output* o) {
    if (o && std::find(outputs_.begin(), outputs_.end(), o) == outputs_.end()) outputs_.push_back(o);
    update_output_state();
}

void WlWindow::on_surface_leave(wl_output* o) {
    std::erase(outputs_, o);
    update_output_state();
}

void WlWindow::update_output_state() {
    int32_t s = 0, mhz = 0;
    for (wl_output* wo : outputs_) {
        if (const Output* out = p_.output(wo)) {
            s = std::max(s, out->scale);
            mhz = std::max(mhz, out->refresh_mhz);
        }
    }
    // Frames at the fastest refresh among the outputs the window is on.
    if (mhz > 1000) pacer_.set_interval(std::chrono::microseconds(1'000'000'000LL / mhz));
    if (!fractional_scale_ && !preferred_int_scale_ && s > 0) apply_scale(static_cast<float>(s));
}

void WlWindow::apply_scale(float s) {
    if (!(s > 0) || s == scale_) return;
    scale_ = s;
    px_ = detail::wl_buffer_size(size_, scale_);
    apply_viewport();
    if (!configured_) return;   // init() reports the settled scale through scale()
    l_.on_scale_changed(s, DipRect{0, 0, size_.w, size_.h});
    l_.on_resized(px_, size_);
    request_frame();
}

// ---------------------------------------------------------------- IWindow

void WlWindow::show(bool activate) {
    if (!surface_) return;
    if (hidden_) {
        hidden_ = false;
        if (remap_) {
            // After a null buffer the toplevel is unmapped; mapping again starts with the initial
            // commit and a configure (xdg-shell). A toplevel that never showed a buffer was never
            // mapped: it keeps its configure, and the compositor sends no new one. mutter also
            // answers a request made while unmapped (set_maximized) at once and then sends nothing
            // for the initial commit: that configure stands. Frames wait for configured_, so it is
            // never left false: a window that waited in vain would never draw again.
            remap_ = false;
            const bool have = configured_hidden_;
            if (!have) configured_ = false;
            wl_surface_commit(surface_);
            if (!have && !wait_configure()) {
                log::warn("wayland", "no configure after showing the window again");
                configured_ = true;
            }
        }
        update_occlusion();
        l_.on_expose();
        request_frame();
    }
    if (activate) activate_window(true);
    p_.flush();
}

void WlWindow::hide() {
    if (!surface_ || hidden_) return;
    wl_surface_attach(surface_, nullptr, 0, 0);
    wl_surface_commit(surface_);
    hidden_ = true;
    remap_ = drawn_;
    drawn_ = false;
    configured_hidden_ = false;
    update_occlusion();
    p_.flush();
}

void WlWindow::close() { destroy(true); }

void WlWindow::set_title(std::u8string_view t) {
    if (!toplevel_) return;
    const std::string s(t.begin(), t.end());
    xdg_toplevel_set_title(toplevel_, s.c_str());
}

void WlWindow::set_placement(const WindowPlacement& pl) {
    if (!toplevel_) return;
    // No global positions on Wayland: the origin is ignored.
    if (pl.fullscreen != fullscreen_) set_fullscreen(pl.fullscreen);
    if (!pl.fullscreen && pl.maximized != maximized_) {
        if (pl.maximized) xdg_toplevel_set_maximized(toplevel_);
        else xdg_toplevel_unset_maximized(toplevel_);
    }
    if (pl.rect.w > 0 && pl.rect.h > 0) {
        const DipSize s{std::max(pl.rect.w, min_.w), std::max(pl.rect.h, min_.h)};
        restore_ = s;
        if (!maximized_ && !fullscreen_ && !tiled_ && (s.w != size_.w || s.h != size_.h)) {
            size_ = s;
            px_ = detail::wl_buffer_size(size_, scale_);
            apply_viewport();
            l_.on_resized(px_, size_);
            request_frame();
        }
    }
    p_.flush();
}

WindowPlacement WlWindow::placement() const {
    WindowPlacement pl;
    const DipSize s = (maximized_ || fullscreen_ || tiled_) ? restore_ : size_;
    pl.rect = DipRect{0, 0, s.w, s.h};
    pl.maximized = maximized_;
    pl.fullscreen = fullscreen_;
    return pl;
}

void WlWindow::set_fullscreen(bool on) {
    if (!toplevel_) return;
    if (on) xdg_toplevel_set_fullscreen(toplevel_, nullptr);
    else xdg_toplevel_unset_fullscreen(toplevel_);
    p_.flush();
}

void WlWindow::minimize() {
    if (toplevel_) xdg_toplevel_set_minimized(toplevel_);
    p_.flush();
}

void WlWindow::toggle_maximize() {
    if (!toplevel_) return;
    if (maximized_) xdg_toplevel_unset_maximized(toplevel_);
    else xdg_toplevel_set_maximized(toplevel_);
    p_.flush();
}

void WlWindow::set_cursor(CursorShape s) {
    if (s == cursor_) return;
    cursor_ = s;
    p_.cursor_changed(this);
}

Result<NativeSurface> WlWindow::create_surface(const SurfaceRequest&) {
    if (!surface_) return make_error(Errc::unavailable, "window is closed");
    NativeSurface s;
    s.ws = WindowSystem::wayland;
    s.display = p_.dpy();
    s.handle = surface_;
    s.shm = p_.shm();
    return s;
}

void WlWindow::destroy_surface() {
    // The wl_surface is the window's and stays; a backend releases its buffers or VkSurface
    // itself, after which another one can attach.
}

void WlWindow::request_frame() {
    if (!surface_ || frame_pending_) return;
    frame_pending_ = true;
    schedule_frame();
}

void WlWindow::schedule_frame() {
    if (occluded_ || frame_timer_) return;
    const auto due = pacer_.due(Clock::now());
    frame_timer_ = p_.loop().add_timer(due, [this] {
        frame_timer_ = 0;
        if (!frame_pending_ || occluded_ || !surface_ || !configured_) return;
        frame_pending_ = false;
        if (!hidden_) drawn_ = true;
        l_.on_frame(pacer_.delivered(Clock::now()));
        p_.flush();
    });
}

void WlWindow::update_occlusion() {
    // Hidden or suspended (minimized, on another workspace, fully covered, xdg-shell 6): no
    // frames, so that no buffer is attached to an unmapped surface and no FIFO present waits
    // for a frame callback that never comes.
    const bool occ = hidden_ || suspended_;
    if (occ == occluded_) return;
    occluded_ = occ;
    l_.on_occluded(occ);
    if (!occ && frame_pending_) schedule_frame();
}

void WlWindow::set_ime_enabled(bool on) {
    ime_enabled_ = on;
    p_.ime_changed(this);
}

void WlWindow::set_ime_cursor_rect(DipRect r) {
    if (r.x == caret_.x && r.y == caret_.y && r.w == caret_.w && r.h == caret_.h) return;
    caret_ = r;
    p_.ime_changed(this);
}

void WlWindow::activate_window(bool with_serial) {
    xdg_activation_v1* a = p_.activation();
    if (!a || !surface_) return;
    xdg_activation_token_v1* t = xdg_activation_v1_get_activation_token(a);
    xdg_activation_token_v1_add_listener(t, &kToken, this);
    if (with_serial && p_.seat() && p_.last_serial()) xdg_activation_token_v1_set_serial(t, p_.last_serial(), p_.seat());
    xdg_activation_token_v1_set_surface(t, surface_);
    xdg_activation_token_v1_set_app_id(t, p_.app_id().c_str());
    xdg_activation_token_v1_commit(t);
    tokens_.push_back(t);
}

void WlWindow::on_activation_token(xdg_activation_token_v1* t, const char* token) {
    // Without an input serial the compositor shows the window as wanting attention instead
    // of raising it (GNOME's "is ready" notice).
    if (surface_ && p_.activation()) xdg_activation_v1_activate(p_.activation(), token, surface_);
    std::erase(tokens_, t);
    xdg_activation_token_v1_destroy(t);
    p_.flush();
}

void WlWindow::request_attention() {
    if (!surface_ || focused_ || urgent_) return;
    urgent_ = true;
    activate_window(false);
    p_.flush();
}

// ---------------------------------------------------------------- input from the platform

void WlWindow::focus(bool in) {
    if (in == focused_) return;
    focused_ = in;
    if (in) urgent_ = false;
    l_.on_focus(in);
}

void WlWindow::key(KeyEvent& k) {
    consumed_ = false;
    l_.on_key(k);
    if (k.action != KeyAction::release && !consumed_ && !k.text.empty()) l_.on_text(k.text);
}

void WlWindow::text(std::u8string_view committed) {
    if (!committed.empty()) l_.on_text(committed);
}

void WlWindow::composition(const Composition& c) { l_.on_composition(c); }

void WlWindow::pointer_enter(DipPoint p) {
    ptr_ = p;
    MouseEvent m;
    m.type = MouseEvent::Type::enter;
    m.pos = p;
    l_.on_mouse(m);
}

void WlWindow::pointer_leave() {
    MouseEvent m;
    m.type = MouseEvent::Type::leave;
    m.pos = ptr_;
    l_.on_mouse(m);
}

void WlWindow::pointer_motion(DipPoint p, uint16_t mods) {
    ptr_ = p;
    MouseEvent m;
    m.type = MouseEvent::Type::move;
    m.mods = mods;
    m.pos = p;
    l_.on_mouse(m);
}

void WlWindow::pointer_button(uint32_t time, uint32_t button, bool pressed, uint16_t mods) {
    const MouseButton b = button_of(button);
    if (b == MouseButton::none) return;
    // The toolkit's title bar and the window's edges (client-side decorations, the quick
    // terminal): the compositor moves, resizes and shows its window menu.
    if (pressed && (csd_ || quick_) && hit_test_ && !fullscreen_) {
        const HitArea a = hit_test_(ptr_);
        if (b == MouseButton::left && a == HitArea::caption) {
            if (clicks_.press(b, time, ptr_) >= 2) {
                clicks_.reset();
                if (!quick_) toggle_maximize();
                return;
            }
            p_.begin_move(toplevel_);
            return;
        }
        if (b == MouseButton::left && !maximized_ && !tiled_) {
            if (const uint32_t edge = detail::xdg_resize_edge(a)) {
                clicks_.reset();
                p_.begin_resize(toplevel_, edge);
                return;
            }
        }
        if (b == MouseButton::right && a == HitArea::caption && !quick_) {
            p_.window_menu(toplevel_, ptr_);
            return;
        }
    }
    MouseEvent m;
    m.type = pressed ? MouseEvent::Type::press : MouseEvent::Type::release;
    m.button = b;
    m.mods = mods;
    m.pos = ptr_;
    if (pressed) m.click_count = clicks_.press(b, time, ptr_);
    l_.on_mouse(m);
}

void WlWindow::scroll(ScrollEvent s) { l_.on_scroll(s); }

// ---------------------------------------------------------------- teardown

void WlWindow::destroy(bool notify) {
    if (frame_timer_) {
        p_.loop().cancel_timer(frame_timer_);
        frame_timer_ = 0;
    }
    const bool had = surface_ != nullptr;
    p_.forget(this);
    for (xdg_activation_token_v1* t : tokens_) xdg_activation_token_v1_destroy(t);
    tokens_.clear();
    if (decoration_) zxdg_toplevel_decoration_v1_destroy(decoration_);
    if (fractional_) wp_fractional_scale_v1_destroy(fractional_);
    if (viewport_) wp_viewport_destroy(viewport_);
    if (toplevel_) xdg_toplevel_destroy(toplevel_);
    if (xdg_surface_) xdg_surface_destroy(xdg_surface_);
    if (surface_) {
        p_.unregister_window(surface_);
        wl_surface_destroy(surface_);
    }
    decoration_ = nullptr;
    fractional_ = nullptr;
    viewport_ = nullptr;
    toplevel_ = nullptr;
    xdg_surface_ = nullptr;
    surface_ = nullptr;
    if (had) p_.flush();
    if (notify && had) l_.on_destroyed();   // last: the listener may delete this window
}

}  // namespace kt::platform::wayland
