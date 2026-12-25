#include "platform_gui/wayland_api_linux.h"

#include <dlfcn.h>

#include <cstdarg>
#include <cstdio>

#include "base/log.h"

KtWaylandFns kt_wl;

namespace kt::wl {

namespace {

// libwayland's own messages ("error in client communication", protocol errors) go to our log
// instead of stderr.
void log_handler(const char* fmt, va_list ap) {
    char buf[512];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    log::warn("wayland", "libwayland: " + s);
}

struct Loaded {
    bool ok = false;
    bool cursor = false;
    std::string why;
};

template <class F>
bool sym(void* lib, F& out, const char* name) {
    out = reinterpret_cast<F>(dlsym(lib, name));
    return out != nullptr;
}

Loaded load_once() {
    Loaded l;
    // Soname only, never a path. Kept loaded for the life of the process.
    void* lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        l.why = "libwayland-client.so.0 is not available";
        return l;
    }
    KtWaylandFns f;
#define KT_WL_REQ(field, name)                         \
    if (!sym(lib, f.field, name)) {                    \
        l.why = "libwayland-client.so.0 lacks " name;   \
        if (std::string_view(name) == "wl_proxy_marshal_flags") l.why += " (libwayland older than 1.20)"; \
        return l;                                      \
    }
    KT_WL_REQ(display_connect, "wl_display_connect")
    KT_WL_REQ(display_disconnect, "wl_display_disconnect")
    KT_WL_REQ(display_get_fd, "wl_display_get_fd")
    KT_WL_REQ(display_dispatch, "wl_display_dispatch")
    KT_WL_REQ(display_dispatch_pending, "wl_display_dispatch_pending")
    KT_WL_REQ(display_dispatch_queue, "wl_display_dispatch_queue")
    KT_WL_REQ(display_dispatch_queue_pending, "wl_display_dispatch_queue_pending")
    KT_WL_REQ(display_flush, "wl_display_flush")
    KT_WL_REQ(display_roundtrip, "wl_display_roundtrip")
    KT_WL_REQ(display_roundtrip_queue, "wl_display_roundtrip_queue")
    KT_WL_REQ(display_prepare_read, "wl_display_prepare_read")
    KT_WL_REQ(display_prepare_read_queue, "wl_display_prepare_read_queue")
    KT_WL_REQ(display_read_events, "wl_display_read_events")
    KT_WL_REQ(display_cancel_read, "wl_display_cancel_read")
    KT_WL_REQ(display_get_error, "wl_display_get_error")
    KT_WL_REQ(display_get_protocol_error, "wl_display_get_protocol_error")
    KT_WL_REQ(display_create_queue, "wl_display_create_queue")
    KT_WL_REQ(event_queue_destroy, "wl_event_queue_destroy")
    KT_WL_REQ(proxy_marshal_flags, "wl_proxy_marshal_flags")
    KT_WL_REQ(proxy_add_listener, "wl_proxy_add_listener")
    KT_WL_REQ(proxy_destroy, "wl_proxy_destroy")
    KT_WL_REQ(proxy_get_user_data, "wl_proxy_get_user_data")
    KT_WL_REQ(proxy_set_user_data, "wl_proxy_set_user_data")
    KT_WL_REQ(proxy_get_version, "wl_proxy_get_version")
    KT_WL_REQ(proxy_set_queue, "wl_proxy_set_queue")
    KT_WL_REQ(proxy_create_wrapper, "wl_proxy_create_wrapper")
    KT_WL_REQ(proxy_wrapper_destroy, "wl_proxy_wrapper_destroy")
    KT_WL_REQ(log_set_handler_client, "wl_log_set_handler_client")
#undef KT_WL_REQ
    if (void* cur = dlopen("libwayland-cursor.so.0", RTLD_NOW | RTLD_LOCAL)) {
        l.cursor = sym(cur, f.cursor_theme_load, "wl_cursor_theme_load") &&
                   sym(cur, f.cursor_theme_destroy, "wl_cursor_theme_destroy") &&
                   sym(cur, f.cursor_theme_get_cursor, "wl_cursor_theme_get_cursor") &&
                   sym(cur, f.cursor_image_get_buffer, "wl_cursor_image_get_buffer");
        if (!l.cursor) {
            f.cursor_theme_load = nullptr;
            f.cursor_theme_destroy = nullptr;
            f.cursor_theme_get_cursor = nullptr;
            f.cursor_image_get_buffer = nullptr;
        }
    }
    kt_wl = f;
    kt_wl.log_set_handler_client(&log_handler);
    l.ok = true;
    return l;
}

const Loaded& loaded() {
    static const Loaded l = load_once();
    return l;
}

}  // namespace

bool load(std::string* why) {
    const Loaded& l = loaded();
    if (!l.ok && why) *why = l.why;
    return l.ok;
}

bool cursor_available() { return loaded().ok && loaded().cursor; }

}  // namespace kt::wl
