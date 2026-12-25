// Internal declarations shared by the Wayland files.
#pragma once

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "platform_gui/loop_parts.h"
#include "platform_gui/platform.h"
#include "platform_gui/wayland_api_linux.h"
#include "platform_gui/wayland_logic.h"
#include "platform_gui/xkb_api_linux.h"

namespace kt::platform::wayland {

class WlPlatform;
class WlWindow;

// prepare_read / poll / read_events / dispatch_pending, an eventfd for post(), waitable fds.
class WlLoop final : public IEventLoop {
public:
    explicit WlLoop(WlPlatform& p);
    ~WlLoop() override;
    bool init();

    int  run() override;
    void quit(int exit_code) override;
    void post(std::function<void()> task) override;
    TimerId add_timer(Clock::time_point deadline, std::function<void()> fn) override;
    void    cancel_timer(TimerId) override;
    Result<void> add_waitable(Waitable, std::function<void()> on_signalled) override;
    void         remove_waitable(Waitable) override;

private:
    void drain_wake_fd();

    WlPlatform& p_;
    detail::TaskQueue tasks_;
    detail::TimerHeap timers_;
    int wake_fd_ = -1;
    struct Waiter {
        int fd;
        std::shared_ptr<std::function<void()>> fn;
    };
    std::vector<Waiter> waiters_;
    bool quit_ = false;
    int exit_code_ = 0;
};

// A data offer (clipboard, primary selection, drag and drop) and the types it announces.
struct Offer {
    wl_data_offer* data = nullptr;                      // clipboard and drag and drop
    zwp_primary_selection_offer_v1* primary = nullptr;  // primary selection
    std::vector<std::string> mimes;
    uint32_t source_actions = 0;
};

// The CLIPBOARD (wl_data_device) and PRIMARY (zwp_primary_selection) selections.
class WlClipboard final : public IClipboard {
public:
    explicit WlClipboard(WlPlatform& p);   // out of line: Read is complete only there
    ~WlClipboard() override;

    void read_text(Selection, std::function<void(Result<std::u8string>)>) override;
    Result<void> write_text(Selection, std::u8string_view text, bool sensitive) override;
    bool has_primary() const override;
    void read_image(std::function<void(Result<std::vector<uint8_t>>)>) override;

    void attach(wl_seat* seat);   // devices of the seat, once the managers are bound
    void shutdown();

    // Offers (owned here; the device listeners call these).
    Offer* new_data_offer(wl_data_offer*);
    Offer* new_primary_offer(zwp_primary_selection_offer_v1*);
    void set_selection(bool primary, Offer*);   // the selection changed; null = empty
    void drop_offer(Offer*);                    // destroys a drag and drop offer
    Offer* find(wl_data_offer*);
    Offer* find_primary(zwp_primary_selection_offer_v1*);
    wl_data_device* device() const { return device_; }

    // Reads `mime` of an offer into a pipe; `done` gets the bytes (UI thread, from the loop).
    void receive(Offer*, std::string_view mime, std::function<void(Result<std::string>)> done);

private:
    struct Read;
    void start_read(int slot, std::string mime);
    void finish(int slot, Result<std::string>);
    void destroy_offer(Offer*);

    static void source_send(void*, wl_data_source*, const char* mime, int32_t fd);
    static void source_cancelled(void*, wl_data_source*);
    static void psource_send(void*, zwp_primary_selection_source_v1*, const char* mime, int32_t fd);
    static void psource_cancelled(void*, zwp_primary_selection_source_v1*);

    WlPlatform& p_;
    wl_data_device* device_ = nullptr;
    zwp_primary_selection_device_v1* pdevice_ = nullptr;
    std::unordered_map<void*, std::unique_ptr<Offer>> offers_;
    std::array<Offer*, 2> selection_{nullptr, nullptr};   // 0 clipboard, 1 primary
    std::array<std::string, 2> owned_;                    // our own text, while we own it
    wl_data_source* source_ = nullptr;
    zwp_primary_selection_source_v1* psource_ = nullptr;
    // Slots: 0 clipboard text, 1 primary text, 2 clipboard image/png.
    struct Slot {
        std::vector<std::function<void(Result<std::string>)>> waiters;
        bool active = false;
    };
    std::array<Slot, 3> slots_;
    std::vector<std::unique_ptr<Read>> reads_;
};

struct Output {
    WlPlatform* platform = nullptr;
    wl_output* o = nullptr;
    uint32_t global = 0;
    int32_t scale = 1;
    int32_t mode_w = 0, mode_h = 0, refresh_mhz = 0;
    std::string name;
};

class WlPlatform final : public IPlatform {
public:
    WlPlatform(const PlatformOptions&, const xkb::Api*);
    ~WlPlatform() override;
    Result<void> init();

    const PlatformInfo& info() const override { return info_; }
    IEventLoop& loop() override { return loop_; }
    Result<std::unique_ptr<IWindow>> create_window(const WindowDesc&, IWindowListener&) override;
    IClipboard& clipboard() override { return clipboard_; }
    WlClipboard& clipboard_impl() { return clipboard_; }
    std::optional<ScreenArea> screen_area(ScreenPick) const override;

    // Shared state for windows and the clipboard.
    wl_display* dpy() const { return dpy_; }
    wl_compositor* compositor() const { return compositor_; }
    uint32_t compositor_version() const { return compositor_v_; }
    wl_shm* shm() const { return shm_; }
    xdg_wm_base* wm() const { return wm_; }
    zxdg_decoration_manager_v1* decorations() const { return deco_; }
    wp_fractional_scale_manager_v1* fractional() const { return fractional_; }
    wp_viewporter* viewporter() const { return viewporter_; }
    xdg_activation_v1* activation() const { return activation_; }
    wl_data_device_manager* data_manager() const { return data_manager_; }
    uint32_t data_manager_version() const { return data_manager_v_; }
    zwp_primary_selection_device_manager_v1* primary_manager() const { return primary_manager_; }
    wl_seat* seat() const { return seat_; }
    uint32_t last_serial() const { return last_serial_; }
    const std::string& app_id() const { return app_id_; }
    WlLoop& wl_loop() { return loop_; }
    const Output* output(wl_output*) const;
    std::vector<const Output*> outputs() const {
        std::vector<const Output*> v;
        for (const auto& o : outputs_) v.push_back(o.get());
        return v;
    }

    void register_window(wl_surface*, WlWindow*);
    void unregister_window(wl_surface*);
    WlWindow* window_of(wl_surface*) const;
    // The pointer's cursor while it is over `w`.
    void cursor_changed(WlWindow* w);
    // The text input follows the keyboard focus; a window calls this when its IME state or
    // caret changed.
    void ime_changed(WlWindow* w);
    // Interactive move / resize / window menu from the latest pointer press.
    void begin_move(xdg_toplevel*);
    void begin_resize(xdg_toplevel*, uint32_t edge);
    void window_menu(xdg_toplevel*, DipPoint at);
    // A window goes away: drop every reference to it.
    void forget(WlWindow*);

    // Dispatches queued events; a broken connection ends the process (as the X11 backend).
    void dispatch_pending();
    void check_connection();
    void flush();

    // Listener entry points (static trampolines in platform_wayland_linux.cpp).
    void on_global(wl_registry*, uint32_t name, const char* iface, uint32_t version);
    void on_global_remove(uint32_t name);
    void on_seat_caps(uint32_t caps);
    void on_output_done(Output&);
    // Keyboard.
    void kb_keymap(uint32_t format, int32_t fd, uint32_t size);
    void kb_enter(uint32_t serial, wl_surface*);
    void kb_leave(wl_surface*);
    void kb_key(uint32_t serial, uint32_t time, uint32_t key, uint32_t state);
    void kb_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
    void kb_repeat_info(int32_t rate, int32_t delay);
    // Pointer.
    void ptr_enter(uint32_t serial, wl_surface*, double x, double y);
    void ptr_leave(wl_surface*);
    void ptr_motion(uint32_t time, double x, double y);
    void ptr_button(uint32_t serial, uint32_t time, uint32_t button, uint32_t state);
    void ptr_axis(uint32_t axis, double value);
    void ptr_axis_source(uint32_t source);
    void ptr_axis_stop(uint32_t axis);
    void ptr_axis_discrete(uint32_t axis, int32_t discrete);
    void ptr_axis_value120(uint32_t axis, int32_t v120);
    void ptr_frame();
    // Text input v3.
    void ti_enter(wl_surface*);
    void ti_leave(wl_surface*);
    void ti_preedit(const char* text, int32_t begin, int32_t end);
    void ti_commit(const char* text);
    void ti_done(uint32_t serial);
    // Drag and drop (wl_data_device).
    void dnd_enter(uint32_t serial, wl_surface*, double x, double y, wl_data_offer*);
    void dnd_leave();
    void dnd_motion(double x, double y);
    void dnd_drop();
    void note_serial(uint32_t s) { last_serial_ = s; }

private:
    void apply_cursor();
    void key_event(uint32_t code, bool press, bool repeat);
    void arm_repeat(uint32_t code);
    void repeat_tick(uint32_t code);
    void stop_repeat();
    void reset_after_grab();
    uint16_t mods_now() const;
    std::u8string compose_text(uint32_t keycode, bool& composing);
    char32_t logical_key(uint32_t keycode) const;
    void reset_keyboard();
    void ime_apply();
    void dnd_status();

    PlatformInfo info_;
    std::string app_id_;
    const xkb::Api* xkb_;
    wl_display* dpy_ = nullptr;
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    uint32_t compositor_v_ = 0;
    wl_shm* shm_ = nullptr;
    xdg_wm_base* wm_ = nullptr;
    zxdg_decoration_manager_v1* deco_ = nullptr;
    wp_fractional_scale_manager_v1* fractional_ = nullptr;
    wp_viewporter* viewporter_ = nullptr;
    wp_cursor_shape_manager_v1* cursor_shape_ = nullptr;
    xdg_activation_v1* activation_ = nullptr;
    wl_data_device_manager* data_manager_ = nullptr;
    uint32_t data_manager_v_ = 0;
    zwp_primary_selection_device_manager_v1* primary_manager_ = nullptr;
    zwp_text_input_manager_v3* ti_manager_ = nullptr;
    wl_seat* seat_ = nullptr;
    uint32_t seat_v_ = 0;
    uint32_t seat_global_ = 0;
    std::vector<std::unique_ptr<Output>> outputs_;
    std::unordered_map<wl_surface*, WlWindow*> windows_;
    uint32_t last_serial_ = 0;

    // Keyboard.
    wl_keyboard* keyboard_ = nullptr;
    xkb_context* xkb_ctx_ = nullptr;
    xkb_keymap* keymap_ = nullptr;
    xkb_state* state_ = nullptr;
    xkb_compose_table* compose_table_ = nullptr;
    xkb_compose_state* compose_ = nullptr;
    uint32_t mod_shift_ = 0, mod_lock_ = 0, mod_ctrl_ = 0, mod_alt_ = 0, mod_num_ = 0, mod_super_ = 0, mod_level3_ = 0;
    WlWindow* kb_focus_ = nullptr;
    uint16_t sides_ = 0;
    int32_t repeat_rate_ = 25, repeat_delay_ = 600;
    uint32_t repeat_code_ = 0;
    TimerId repeat_timer_ = 0;

    // Pointer.
    wl_pointer* pointer_ = nullptr;
    wp_cursor_shape_device_v1* shape_device_ = nullptr;
    wl_surface* cursor_surface_ = nullptr;
    wl_cursor_theme* cursor_theme_ = nullptr;
    int32_t cursor_theme_scale_ = 0;
    WlWindow* ptr_focus_ = nullptr;
    uint32_t ptr_serial_ = 0;   // the latest enter: set_cursor needs it
    DipPoint ptr_pos_;
    detail::AxisFrame axis_;
    bool scroll_gesture_ = false;

    // Text input.
    zwp_text_input_v3* ti_ = nullptr;
    WlWindow* ti_focus_ = nullptr;
    bool ti_enabled_ = false;
    uint32_t ti_commits_ = 0;   // done() serial check
    std::optional<std::string> ti_preedit_text_;
    int32_t ti_preedit_begin_ = 0, ti_preedit_end_ = 0;
    std::optional<std::string> ti_commit_text_;
    bool ti_composing_ = false;

    // Drag and drop.
    Offer* dnd_offer_ = nullptr;
    WlWindow* dnd_window_ = nullptr;
    uint32_t dnd_serial_ = 0;
    DipPoint dnd_pos_;
    bool dnd_accept_ = false;
    bool dnd_paths_ = false;

    WlLoop loop_;
    WlClipboard clipboard_;
};

// Windows (window_wayland_linux.cpp).
class WlWindow final : public IWindow {
public:
    WlWindow(WlPlatform& p, IWindowListener& l);
    ~WlWindow() override;
    Result<void> init(const WindowDesc&);

    void show(bool activate) override;
    void hide() override;
    void close() override;
    void set_title(std::u8string_view) override;
    void set_placement(const WindowPlacement&) override;
    WindowPlacement placement() const override;
    void set_fullscreen(bool) override;
    void minimize() override;
    void toggle_maximize() override;
    void set_cursor(CursorShape) override;
    void set_hit_test(std::function<HitArea(DipPoint)> fn) override { hit_test_ = std::move(fn); }
    float scale() const override { return scale_; }
    PxSize client_size_px() const override { return px_; }
    DipSize client_size() const override { return size_; }
    bool focused() const override { return focused_; }
    bool client_decorations() const override { return csd_; }
    Result<NativeSurface> create_surface(const SurfaceRequest&) override;
    void destroy_surface() override;
    void request_frame() override;
    void set_ime_enabled(bool) override;
    void set_ime_cursor_rect(DipRect caret) override;
    void set_secure_input(bool) override {}
    void request_attention() override;
    void consume_key() override { consumed_ = true; }

    // From the platform.
    wl_surface* surface() const { return surface_; }
    CursorShape cursor() const { return cursor_; }
    bool ime_enabled() const { return ime_enabled_; }
    DipRect caret() const { return caret_; }
    IWindowListener& listener() { return l_; }
    void focus(bool in);
    void key(KeyEvent& k);
    void text(std::u8string_view committed);
    void composition(const Composition& c);
    void pointer_enter(DipPoint);
    void pointer_leave();
    void pointer_motion(DipPoint, uint16_t mods);
    void pointer_button(uint32_t time, uint32_t button, bool pressed, uint16_t mods);
    void scroll(ScrollEvent);
    // Drag and drop.
    DropEffect drag_over(const DragOverEvent& d) { return l_.on_drag_over(d); }
    void drop(const DropEvent& e) { l_.on_drop(e); }

    // Listener entry points.
    void on_xdg_configure(uint32_t serial);
    void on_toplevel_configure(int32_t w, int32_t h, wl_array* states);
    void on_toplevel_close();
    void on_preferred_scale(float scale);
    void on_preferred_buffer_scale(int32_t factor);
    void on_surface_enter(wl_output*);
    void on_surface_leave(wl_output*);
    void on_decoration_mode(uint32_t mode);
    void on_activation_token(xdg_activation_token_v1*, const char* token);

private:
    bool wait_configure();
    void apply_scale(float s);
    void apply_viewport();
    void update_output_state();
    void update_occlusion();
    void activate_window(bool with_serial);
    void schedule_frame();
    void destroy(bool notify);

    WlPlatform& p_;
    IWindowListener& l_;
    wl_surface* surface_ = nullptr;
    xdg_surface* xdg_surface_ = nullptr;
    xdg_toplevel* toplevel_ = nullptr;
    zxdg_toplevel_decoration_v1* decoration_ = nullptr;
    wp_fractional_scale_v1* fractional_ = nullptr;
    wp_viewport* viewport_ = nullptr;
    std::vector<wl_output*> outputs_;   // the surface is on these
    float scale_ = 1;
    bool fractional_scale_ = false;      // the compositor sent a preferred fractional scale
    bool preferred_int_scale_ = false;   // wl_surface.preferred_buffer_scale (v6) arrived
    DipSize size_{800, 500};
    DipSize min_{1, 1};
    DipSize restore_{800, 500};   // the normal size while maximized, fullscreen or tiled
    PxSize px_{800, 500};
    bool configured_ = false;
    bool created_ = false;   // init() is done: size changes go to the listener
    bool hidden_ = false;
    // A frame went to the listener while shown: its presenter attached a buffer, so the toplevel is
    // mapped, and hide() unmaps it (show() must then do the initial commit and wait for a configure).
    bool drawn_ = false;
    bool remap_ = false;
    bool configured_hidden_ = false;   // a configure came while unmapped (mutter answers requests at once)
    bool focused_ = false;
    bool maximized_ = false;
    bool fullscreen_ = false;
    bool tiled_ = false;
    bool suspended_ = false;
    bool resizing_ = false;
    bool csd_ = false;
    bool quick_ = false;
    bool occluded_ = false;
    bool frame_pending_ = false;
    TimerId frame_timer_ = 0;
    detail::FramePacer pacer_;
    detail::ClickCounter clicks_;
    std::function<HitArea(DipPoint)> hit_test_;
    CursorShape cursor_ = CursorShape::arrow;
    bool ime_enabled_ = true;
    DipRect caret_;
    bool consumed_ = false;
    bool urgent_ = false;
    DipPoint ptr_;
    // Pending configure (xdg_toplevel.configure before xdg_surface.configure).
    struct PendingConfigure {
        int32_t w = 0, h = 0;
        bool maximized = false, fullscreen = false, activated = false, tiled = false, suspended = false, resizing = false;
    } pending_;
    std::vector<xdg_activation_token_v1*> tokens_;
};

}  // namespace kt::platform::wayland
