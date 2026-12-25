// Wayland platform: the display connection, the event loop, the seat (keyboard through
// xkbcommon, pointer, text-input-v3), cursors, outputs, the clipboard and drag and drop.
// Windows are in window_wayland_linux.cpp.
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

#include "base/log.h"
#include "platform_gui/keyboard.h"
#include "platform_gui/utf.h"
#include "platform_gui/wayland_internal_linux.h"

namespace kt::platform::wayland {

Result<std::unique_ptr<IPlatform>> create_wayland_platform(const PlatformOptions& opts);

namespace {

constexpr auto kClipboardTimeout = std::chrono::seconds(2);

std::u8string filter_text(std::u8string_view s) {
    std::u8string out;
    while (!s.empty()) {
        size_t n = 0;
        const char32_t c = detail::utf8_first(s, &n);
        s.remove_prefix(n);
        if (detail::is_text_char(c)) detail::utf8_append(out, c);
    }
    return out;
}

std::u8string u8(std::string_view s) { return std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()); }

WlPlatform* P(void* d) { return static_cast<WlPlatform*>(d); }

}  // namespace

// ---------------------------------------------------------------- WlLoop

WlLoop::WlLoop(WlPlatform& p) : p_(p) {}

WlLoop::~WlLoop() {
    if (wake_fd_ >= 0) close(wake_fd_);
}

bool WlLoop::init() {
    wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    return wake_fd_ >= 0;
}

void WlLoop::drain_wake_fd() {
    uint64_t buf[8];
    while (read(wake_fd_, buf, sizeof buf) > 0) {
    }
}

int WlLoop::run() {
    wl_display* dpy = p_.dpy();
    const int wfd = wl_display_get_fd(dpy);
    std::vector<pollfd> fds;
    while (!quit_) {
        p_.dispatch_pending();
        tasks_.drain();
        timers_.run_due(Clock::now());
        if (quit_) break;

        // Events already read into the queue are dispatched before sleeping: prepare_read
        // fails while the queue is not empty.
        while (wl_display_prepare_read(dpy) != 0) p_.dispatch_pending();
        // Requests made by the handlers above go out before the wait. EAGAIN: the socket is
        // full, wait for it to drain as well.
        bool want_write = false;
        if (wl_display_flush(dpy) < 0) {
            if (errno == EAGAIN) {
                want_write = true;
            } else {
                wl_display_cancel_read(dpy);
                p_.check_connection();
            }
        }
        int timeout = detail::wait_timeout_ms(timers_.next_deadline(), Clock::now(), 60'000);
        if (!tasks_.empty()) timeout = 0;

        fds.clear();
        fds.push_back(pollfd{wfd, static_cast<short>(POLLIN | (want_write ? POLLOUT : 0)), 0});
        fds.push_back(pollfd{wake_fd_, POLLIN, 0});
        for (const Waiter& w : waiters_) fds.push_back(pollfd{w.fd, POLLIN, 0});
        const int n = poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout);
        if (n < 0) {
            wl_display_cancel_read(dpy);
            if (errno == EINTR) continue;
            log::error("wayland", std::string("poll failed: ") + std::strerror(errno));
            return 1;
        }
        if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
            if (wl_display_read_events(dpy) < 0) p_.check_connection();
        } else {
            wl_display_cancel_read(dpy);
        }
        if (fds[1].revents) drain_wake_fd();
        // Copy: a callback may add or remove waitables.
        std::vector<std::shared_ptr<std::function<void()>>> ready;
        for (size_t i = 2; i < fds.size(); ++i) {
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) ready.push_back(waiters_[i - 2].fn);
        }
        for (auto& fn : ready) (*fn)();
    }
    quit_ = false;
    return exit_code_;
}

void WlLoop::quit(int exit_code) {
    exit_code_ = exit_code;
    quit_ = true;
}

void WlLoop::post(std::function<void()> task) {
    if (tasks_.push(std::move(task))) {
        const uint64_t one = 1;
        ssize_t r;
        do {
            r = write(wake_fd_, &one, sizeof one);
        } while (r < 0 && errno == EINTR);
    }
}

TimerId WlLoop::add_timer(Clock::time_point deadline, std::function<void()> fn) {
    return timers_.add(deadline, std::move(fn));
}

void WlLoop::cancel_timer(TimerId id) { timers_.cancel(id); }

Result<void> WlLoop::add_waitable(Waitable fd, std::function<void()> on_signalled) {
    if (fd < 0) return make_error(Errc::invalid_argument, "negative fd");
    for (const Waiter& w : waiters_) {
        if (w.fd == fd) return make_error(Errc::busy, "fd already registered");
    }
    waiters_.push_back(Waiter{fd, std::make_shared<std::function<void()>>(std::move(on_signalled))});
    return {};
}

void WlLoop::remove_waitable(Waitable fd) {
    std::erase_if(waiters_, [fd](const Waiter& w) { return w.fd == fd; });
}

// ---------------------------------------------------------------- WlClipboard

// A pipe read in progress: data_offer.receive writes into it.
struct WlClipboard::Read {
    int fd = -1;
    std::string data;
    std::function<void(Result<std::string>)> done;
    TimerId timeout = 0;
};

WlClipboard::WlClipboard(WlPlatform& p) : p_(p) {}

namespace {

const wl_data_offer_listener kDataOffer = {
    [](void* d, wl_data_offer*, const char* mime) { static_cast<Offer*>(d)->mimes.emplace_back(mime); },
    [](void* d, wl_data_offer*, uint32_t actions) { static_cast<Offer*>(d)->source_actions = actions; },
    [](void*, wl_data_offer*, uint32_t) {},
};

const zwp_primary_selection_offer_v1_listener kPrimaryOffer = {
    [](void* d, zwp_primary_selection_offer_v1*, const char* mime) { static_cast<Offer*>(d)->mimes.emplace_back(mime); },
};

const wl_data_device_listener kDataDevice = {
    // data_offer: a new offer; selection / enter say what it is for.
    [](void* d, wl_data_device*, wl_data_offer* o) { P(d)->clipboard_impl().new_data_offer(o); },
    [](void* d, wl_data_device*, uint32_t serial, wl_surface* s, wl_fixed_t x, wl_fixed_t y, wl_data_offer* o) {
        P(d)->dnd_enter(serial, s, wl_fixed_to_double(x), wl_fixed_to_double(y), o);
    },
    [](void* d, wl_data_device*) { P(d)->dnd_leave(); },
    [](void* d, wl_data_device*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
        P(d)->dnd_motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
    },
    [](void* d, wl_data_device*) { P(d)->dnd_drop(); },
    [](void* d, wl_data_device*, wl_data_offer* o) {
        WlClipboard& c = P(d)->clipboard_impl();
        c.set_selection(false, o ? c.find(o) : nullptr);
    },
};

const zwp_primary_selection_device_v1_listener kPrimaryDevice = {
    [](void* d, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* o) {
        P(d)->clipboard_impl().new_primary_offer(o);
    },
    [](void* d, zwp_primary_selection_device_v1*, zwp_primary_selection_offer_v1* o) {
        WlClipboard& c = P(d)->clipboard_impl();
        c.set_selection(true, o ? c.find_primary(o) : nullptr);
    },
};

// Writes our text into a receiver's pipe without blocking the UI thread: a large text and a
// slow reader would otherwise stall it.
void send_text(int32_t fd, std::string text) {
    std::thread([fd, text = std::move(text)] {
        const int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        size_t off = 0;
        while (off < text.size()) {
            const ssize_t n = write(fd, text.data() + off, text.size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            off += static_cast<size_t>(n);
        }
        close(fd);
    }).detach();
}

std::string latin1_of(std::string_view utf8) {
    std::string out;
    std::u8string_view v(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
    while (!v.empty()) {
        size_t n = 0;
        const char32_t c = detail::utf8_first(v, &n);
        v.remove_prefix(n);
        out.push_back(c < 0x100 ? static_cast<char>(c) : '?');
    }
    return out;
}

}  // namespace

WlClipboard::~WlClipboard() { shutdown(); }

void WlClipboard::attach(wl_seat* seat) {
    if (p_.data_manager() && !device_) {
        device_ = wl_data_device_manager_get_data_device(p_.data_manager(), seat);
        wl_data_device_add_listener(device_, &kDataDevice, &p_);
    }
    if (p_.primary_manager() && !pdevice_) {
        pdevice_ = zwp_primary_selection_device_manager_v1_get_device(p_.primary_manager(), seat);
        zwp_primary_selection_device_v1_add_listener(pdevice_, &kPrimaryDevice, &p_);
    }
}

void WlClipboard::shutdown() {
    for (int i = 0; i < 3; ++i)
        if (slots_[static_cast<size_t>(i)].active) finish(i, make_error(Errc::unavailable, "platform shut down"));
    for (auto& r : reads_) {
        if (r->timeout) p_.loop().cancel_timer(r->timeout);
        if (r->fd >= 0) {
            p_.loop().remove_waitable(r->fd);
            close(r->fd);
        }
    }
    reads_.clear();
    for (auto& [k, o] : offers_) {
        if (o->data) wl_data_offer_destroy(o->data);
        if (o->primary) zwp_primary_selection_offer_v1_destroy(o->primary);
    }
    offers_.clear();
    selection_ = {nullptr, nullptr};
    if (source_) wl_data_source_destroy(source_);
    if (psource_) zwp_primary_selection_source_v1_destroy(psource_);
    source_ = nullptr;
    psource_ = nullptr;
    if (device_) {
        if (p_.data_manager_version() >= 2) wl_data_device_release(device_);
        else wl_data_device_destroy(device_);
    }
    if (pdevice_) zwp_primary_selection_device_v1_destroy(pdevice_);
    device_ = nullptr;
    pdevice_ = nullptr;
}

bool WlClipboard::has_primary() const { return pdevice_ != nullptr; }

Offer* WlClipboard::new_data_offer(wl_data_offer* o) {
    auto off = std::make_unique<Offer>();
    off->data = o;
    wl_data_offer_add_listener(o, &kDataOffer, off.get());
    Offer* raw = off.get();
    offers_[o] = std::move(off);
    return raw;
}

Offer* WlClipboard::new_primary_offer(zwp_primary_selection_offer_v1* o) {
    auto off = std::make_unique<Offer>();
    off->primary = o;
    zwp_primary_selection_offer_v1_add_listener(o, &kPrimaryOffer, off.get());
    Offer* raw = off.get();
    offers_[o] = std::move(off);
    return raw;
}

Offer* WlClipboard::find(wl_data_offer* o) {
    auto it = offers_.find(o);
    return it == offers_.end() ? nullptr : it->second.get();
}

Offer* WlClipboard::find_primary(zwp_primary_selection_offer_v1* o) {
    auto it = offers_.find(o);
    return it == offers_.end() ? nullptr : it->second.get();
}

void WlClipboard::destroy_offer(Offer* o) {
    if (!o) return;
    for (Offer*& s : selection_)
        if (s == o) s = nullptr;
    void* key = o->data ? static_cast<void*>(o->data) : static_cast<void*>(o->primary);
    if (o->data) wl_data_offer_destroy(o->data);
    if (o->primary) zwp_primary_selection_offer_v1_destroy(o->primary);
    offers_.erase(key);
}

void WlClipboard::set_selection(bool primary, Offer* o) {
    const auto i = static_cast<size_t>(primary ? 1 : 0);
    if (selection_[i] && selection_[i] != o) destroy_offer(selection_[i]);
    selection_[i] = o;
}

void WlClipboard::drop_offer(Offer* o) { destroy_offer(o); }

void WlClipboard::receive(Offer* o, std::string_view mime, std::function<void(Result<std::string>)> done) {
    int fds[2];
    if (!o || pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        done(make_error(Errc::os_error, "pipe failed"));
        return;
    }
    const std::string m(mime);
    if (o->data) wl_data_offer_receive(o->data, m.c_str(), fds[1]);
    else zwp_primary_selection_offer_v1_receive(o->primary, m.c_str(), fds[1]);
    close(fds[1]);   // the source has its own copy
    p_.flush();
    auto r = std::make_unique<Read>();
    r->fd = fds[0];
    r->done = std::move(done);
    Read* raw = r.get();
    reads_.push_back(std::move(r));
    auto end = [this, raw](Result<std::string> res) {
        if (raw->timeout) p_.loop().cancel_timer(raw->timeout);
        p_.loop().remove_waitable(raw->fd);
        close(raw->fd);
        auto cb = std::move(raw->done);
        std::erase_if(reads_, [raw](const std::unique_ptr<Read>& x) { return x.get() == raw; });
        if (cb) cb(std::move(res));
    };
    raw->timeout = p_.loop().add_timer(Clock::now() + kClipboardTimeout, [raw, end] {
        raw->timeout = 0;
        end(make_error(Errc::timeout, "selection owner did not answer"));
    });
    (void)p_.loop().add_waitable(raw->fd, [this, raw, end] {
        char buf[65536];
        for (;;) {
            const ssize_t n = read(raw->fd, buf, sizeof buf);
            if (n > 0) {
                if (raw->data.size() + static_cast<size_t>(n) > kMaxBytes) {
                    end(make_error(Errc::invalid_argument, "selection exceeds the size limit"));
                    return;
                }
                raw->data.append(buf, static_cast<size_t>(n));
                // Data keeps coming: the owner is alive, keep the timeout fresh.
                if (raw->timeout) p_.loop().cancel_timer(raw->timeout);
                raw->timeout = p_.loop().add_timer(Clock::now() + kClipboardTimeout, [raw, end] {
                    raw->timeout = 0;
                    end(make_error(Errc::timeout, "selection owner stopped sending"));
                });
                continue;
            }
            if (n == 0) {
                end(std::move(raw->data));
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN) return;   // more later
            end(make_error(Errc::os_error, std::string("reading the selection failed: ") + std::strerror(errno)));
            return;
        }
    });
}

void WlClipboard::start_read(int slot, std::string mime) {
    Slot& s = slots_[static_cast<size_t>(slot)];
    s.active = true;
    Offer* o = selection_[slot == 1 ? 1 : 0];
    if (!o) {
        p_.loop().post([this, slot] { finish(slot, std::string()); });
        return;
    }
    const bool latin1 = mime == "STRING";
    receive(o, mime, [this, slot, latin1](Result<std::string> r) {
        if (r && latin1) {
            const std::u8string u = detail::latin1_to_utf8(*r);
            r = std::string(u.begin(), u.end());
        }
        finish(slot, std::move(r));
    });
}

void WlClipboard::finish(int slot, Result<std::string> r) {
    Slot& s = slots_[static_cast<size_t>(slot)];
    s.active = false;
    auto waiters = std::move(s.waiters);
    s.waiters.clear();
    for (auto& w : waiters) w(r);
}

void WlClipboard::read_text(Selection sel, std::function<void(Result<std::u8string>)> cb) {
    const int slot = sel == Selection::clipboard ? 0 : 1;
    const auto i = static_cast<size_t>(slot);
    if ((slot == 0 && source_) || (slot == 1 && psource_)) {
        p_.loop().post([cb = std::move(cb), text = owned_[i]] { cb(u8(text)); });
        return;
    }
    slots_[i].waiters.push_back([cb = std::move(cb)](Result<std::string> r) {
        if (!r) {
            cb(make_error(r.error().code, r.error().what));
            return;
        }
        cb(u8(*r));
    });
    if (slots_[i].active) return;
    Offer* o = selection_[i];
    const std::string_view mime = o ? detail::pick_text_mime(o->mimes) : std::string_view{};
    if (mime.empty()) {
        slots_[i].active = true;
        p_.loop().post([this, slot] { finish(slot, std::string()); });
        return;
    }
    start_read(slot, std::string(mime));
}

void WlClipboard::read_image(std::function<void(Result<std::vector<uint8_t>>)> cb) {
    if (source_) {   // our own clipboard holds text only
        p_.loop().post([cb = std::move(cb)] { cb(std::vector<uint8_t>{}); });
        return;
    }
    slots_[2].waiters.push_back([cb = std::move(cb)](Result<std::string> r) {
        if (!r) {
            cb(make_error(r.error().code, r.error().what));
            return;
        }
        static constexpr char kSig[] = "\x89PNG\r\n\x1a\n";
        if (r->size() < 8 || r->compare(0, 8, kSig, 8) != 0) {
            cb(std::vector<uint8_t>{});
            return;
        }
        cb(std::vector<uint8_t>(r->begin(), r->end()));
    });
    if (slots_[2].active) return;
    Offer* o = selection_[0];
    const bool png = o && std::find(o->mimes.begin(), o->mimes.end(), "image/png") != o->mimes.end();
    if (!png) {
        slots_[2].active = true;
        p_.loop().post([this] { finish(2, std::string()); });
        return;
    }
    slots_[2].active = true;
    receive(o, "image/png", [this](Result<std::string> r) { finish(2, std::move(r)); });
}

void WlClipboard::source_send(void* d, wl_data_source*, const char* mime, int32_t fd) {
    auto* c = static_cast<WlClipboard*>(d);
    std::string text = c->owned_[0];
    if (std::string_view(mime) == "STRING") text = latin1_of(text);
    send_text(fd, std::move(text));
}

void WlClipboard::source_cancelled(void* d, wl_data_source* s) {
    auto* c = static_cast<WlClipboard*>(d);
    if (c->source_ == s) {
        c->source_ = nullptr;
        c->owned_[0].clear();
    }
    wl_data_source_destroy(s);
}

void WlClipboard::psource_send(void* d, zwp_primary_selection_source_v1*, const char* mime, int32_t fd) {
    auto* c = static_cast<WlClipboard*>(d);
    std::string text = c->owned_[1];
    if (std::string_view(mime) == "STRING") text = latin1_of(text);
    send_text(fd, std::move(text));
}

void WlClipboard::psource_cancelled(void* d, zwp_primary_selection_source_v1* s) {
    auto* c = static_cast<WlClipboard*>(d);
    if (c->psource_ == s) {
        c->psource_ = nullptr;
        c->owned_[1].clear();
    }
    zwp_primary_selection_source_v1_destroy(s);
}

Result<void> WlClipboard::write_text(Selection sel, std::u8string_view text, bool /*sensitive*/) {
    // Wayland has no clipboard history protocol; `sensitive` has nothing to mark.
    const uint32_t serial = p_.last_serial();
    if (sel == Selection::clipboard) {
        if (!device_) return make_error(Errc::not_supported, "the compositor has no data device");
        static const wl_data_source_listener kSource = {
            [](void*, wl_data_source*, const char*) {}, &WlClipboard::source_send, &WlClipboard::source_cancelled,
            [](void*, wl_data_source*) {}, [](void*, wl_data_source*) {}, [](void*, wl_data_source*, uint32_t) {},
        };
        wl_data_source* src = wl_data_device_manager_create_data_source(p_.data_manager());
        for (std::string_view m : detail::text_mimes_we_offer()) wl_data_source_offer(src, std::string(m).c_str());
        wl_data_source_add_listener(src, &kSource, this);
        if (source_) wl_data_source_destroy(source_);
        source_ = src;
        owned_[0].assign(text.begin(), text.end());
        wl_data_device_set_selection(device_, src, serial);
    } else {
        if (!pdevice_) return make_error(Errc::not_supported, "the compositor has no primary selection");
        static const zwp_primary_selection_source_v1_listener kPSource = {&WlClipboard::psource_send,
                                                                          &WlClipboard::psource_cancelled};
        zwp_primary_selection_source_v1* src = zwp_primary_selection_device_manager_v1_create_source(p_.primary_manager());
        for (std::string_view m : detail::text_mimes_we_offer())
            zwp_primary_selection_source_v1_offer(src, std::string(m).c_str());
        zwp_primary_selection_source_v1_add_listener(src, &kPSource, this);
        if (psource_) zwp_primary_selection_source_v1_destroy(psource_);
        psource_ = src;
        owned_[1].assign(text.begin(), text.end());
        zwp_primary_selection_device_v1_set_selection(pdevice_, src, serial);
    }
    p_.flush();
    return {};
}

// ---------------------------------------------------------------- listeners of the platform

namespace {

const wl_registry_listener kRegistry = {
    [](void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t v) { P(d)->on_global(r, name, iface, v); },
    [](void* d, wl_registry*, uint32_t name) { P(d)->on_global_remove(name); },
};

const xdg_wm_base_listener kWmBase = {
    [](void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); },
};

const wl_seat_listener kSeat = {
    [](void* d, wl_seat*, uint32_t caps) { P(d)->on_seat_caps(caps); },
    [](void*, wl_seat*, const char*) {},
};

const wl_output_listener kOutput = {
    [](void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {},
    [](void* d, wl_output*, uint32_t flags, int32_t w, int32_t h, int32_t refresh) {
        auto* o = static_cast<Output*>(d);
        if (flags & WL_OUTPUT_MODE_CURRENT) {
            o->mode_w = w;
            o->mode_h = h;
            o->refresh_mhz = refresh;
        }
    },
    [](void* d, wl_output*) {
        auto* o = static_cast<Output*>(d);
        o->platform->on_output_done(*o);
    },
    [](void* d, wl_output*, int32_t factor) { static_cast<Output*>(d)->scale = factor > 0 ? factor : 1; },
    [](void* d, wl_output*, const char* name) { static_cast<Output*>(d)->name = name; },
    [](void*, wl_output*, const char*) {},
};

const wl_keyboard_listener kKeyboard = {
    [](void* d, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) { P(d)->kb_keymap(format, fd, size); },
    [](void* d, wl_keyboard*, uint32_t serial, wl_surface* s, wl_array*) { P(d)->kb_enter(serial, s); },
    [](void* d, wl_keyboard*, uint32_t, wl_surface* s) { P(d)->kb_leave(s); },
    [](void* d, wl_keyboard*, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
        P(d)->kb_key(serial, time, key, state);
    },
    [](void* d, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
        P(d)->kb_modifiers(dep, lat, lock, group);
    },
    [](void* d, wl_keyboard*, int32_t rate, int32_t delay) { P(d)->kb_repeat_info(rate, delay); },
};

const wl_pointer_listener kPointer = {
    [](void* d, wl_pointer*, uint32_t serial, wl_surface* s, wl_fixed_t x, wl_fixed_t y) {
        P(d)->ptr_enter(serial, s, wl_fixed_to_double(x), wl_fixed_to_double(y));
    },
    [](void* d, wl_pointer*, uint32_t, wl_surface* s) { P(d)->ptr_leave(s); },
    [](void* d, wl_pointer*, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
        P(d)->ptr_motion(time, wl_fixed_to_double(x), wl_fixed_to_double(y));
    },
    [](void* d, wl_pointer*, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
        P(d)->ptr_button(serial, time, button, state);
    },
    [](void* d, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) { P(d)->ptr_axis(axis, wl_fixed_to_double(value)); },
    [](void* d, wl_pointer*) { P(d)->ptr_frame(); },
    [](void* d, wl_pointer*, uint32_t source) { P(d)->ptr_axis_source(source); },
    [](void* d, wl_pointer*, uint32_t, uint32_t axis) { P(d)->ptr_axis_stop(axis); },
    [](void* d, wl_pointer*, uint32_t axis, int32_t discrete) { P(d)->ptr_axis_discrete(axis, discrete); },
    [](void* d, wl_pointer*, uint32_t axis, int32_t v120) { P(d)->ptr_axis_value120(axis, v120); },
    [](void*, wl_pointer*, uint32_t, uint32_t) {},
};

const zwp_text_input_v3_listener kTextInput = {
    [](void* d, zwp_text_input_v3*, wl_surface* s) { P(d)->ti_enter(s); },
    [](void* d, zwp_text_input_v3*, wl_surface* s) { P(d)->ti_leave(s); },
    [](void* d, zwp_text_input_v3*, const char* text, int32_t b, int32_t e) { P(d)->ti_preedit(text, b, e); },
    [](void* d, zwp_text_input_v3*, const char* text) { P(d)->ti_commit(text); },
    [](void*, zwp_text_input_v3*, uint32_t, uint32_t) {},
    [](void* d, zwp_text_input_v3*, uint32_t serial) { P(d)->ti_done(serial); },
};

}  // namespace

// ---------------------------------------------------------------- WlPlatform

WlPlatform::WlPlatform(const PlatformOptions& opts, const xkb::Api* xkb)
    : xkb_(xkb), loop_(*this), clipboard_(*this) {
    app_id_ = opts.app_id + (opts.profile.empty() ? "" : "." + opts.profile);
    info_.ws = WindowSystem::wayland;
    info_.elevated = geteuid() == 0;
    utsname u{};
    if (uname(&u) == 0) info_.os_version = u.release;
}

WlPlatform::~WlPlatform() {
    if (!dpy_) return;
    stop_repeat();
    clipboard_.shutdown();
    if (ti_) zwp_text_input_v3_destroy(ti_);
    if (shape_device_) wp_cursor_shape_device_v1_destroy(shape_device_);
    if (cursor_theme_) wl_cursor_theme_destroy(cursor_theme_);
    if (cursor_surface_) wl_surface_destroy(cursor_surface_);
    if (pointer_) {
        if (seat_v_ >= 3) wl_pointer_release(pointer_);
        else wl_pointer_destroy(pointer_);
    }
    if (keyboard_) {
        if (seat_v_ >= 3) wl_keyboard_release(keyboard_);
        else wl_keyboard_destroy(keyboard_);
    }
    if (compose_) xkb_->xkb_compose_state_unref(compose_);
    if (compose_table_) xkb_->xkb_compose_table_unref(compose_table_);
    if (state_) xkb_->xkb_state_unref(state_);
    if (keymap_) xkb_->xkb_keymap_unref(keymap_);
    if (xkb_ctx_) xkb_->xkb_context_unref(xkb_ctx_);
    for (auto& o : outputs_) {
        if (o->o) {
            if (wl_output_get_version(o->o) >= 3) wl_output_release(o->o);
            else wl_output_destroy(o->o);
        }
    }
    outputs_.clear();
    if (ti_manager_) zwp_text_input_manager_v3_destroy(ti_manager_);
    if (primary_manager_) zwp_primary_selection_device_manager_v1_destroy(primary_manager_);
    if (data_manager_) wl_data_device_manager_destroy(data_manager_);
    if (activation_) xdg_activation_v1_destroy(activation_);
    if (cursor_shape_) wp_cursor_shape_manager_v1_destroy(cursor_shape_);
    if (viewporter_) wp_viewporter_destroy(viewporter_);
    if (fractional_) wp_fractional_scale_manager_v1_destroy(fractional_);
    if (deco_) zxdg_decoration_manager_v1_destroy(deco_);
    if (wm_) xdg_wm_base_destroy(wm_);
    if (seat_) {
        if (seat_v_ >= 5) wl_seat_release(seat_);
        else wl_seat_destroy(seat_);
    }
    if (shm_) wl_shm_destroy(shm_);
    if (compositor_) wl_compositor_destroy(compositor_);
    if (registry_) wl_registry_destroy(registry_);
    wl_display_flush(dpy_);
    wl_display_disconnect(dpy_);
    dpy_ = nullptr;
}

Result<void> WlPlatform::init() {
    // Compose tables follow LC_CTYPE; a GUI started with LC_CTYPE=C gets the user's locale for
    // character classification only (as the X11 backend).
    if (const char* cur = std::setlocale(LC_CTYPE, nullptr); cur && (!std::strcmp(cur, "C") || !std::strcmp(cur, "POSIX"))) {
        std::setlocale(LC_CTYPE, "");
    }
    dpy_ = wl_display_connect(nullptr);
    if (!dpy_) return make_error(Errc::unavailable, std::string("cannot connect to the Wayland compositor: ") + std::strerror(errno));
    registry_ = wl_display_get_registry(dpy_);
    wl_registry_add_listener(registry_, &kRegistry, this);
    if (wl_display_roundtrip(dpy_) < 0) return make_error(Errc::unavailable, "the Wayland connection failed");
    if (!compositor_) return make_error(Errc::unavailable, "the compositor has no wl_compositor");
    if (!wm_) return make_error(Errc::unavailable, "the compositor has no xdg_wm_base (xdg-shell)");
    if (!shm_) return make_error(Errc::unavailable, "the compositor has no wl_shm");
    xkb_ctx_ = xkb_->xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!xkb_ctx_) return make_error(Errc::unavailable, "xkb_context_new failed");
    // xkbcommon writes its errors to stderr; the ones that matter come back as failures here.
    xkb_->xkb_context_set_log_level(xkb_ctx_, XKB_LOG_LEVEL_CRITICAL);
    if (xkb_->has_compose()) {
        // The locale in effect, not the variables: LC_CTYPE=UTF-8 (what macOS's ssh sends) is no
        // locale, setlocale keeps "C" then, and xkbcommon has a table for "C" but none for "UTF-8".
        const char* cur = std::setlocale(LC_CTYPE, nullptr);
        const std::string loc = cur && *cur ? cur : "C";
        compose_table_ = xkb_->xkb_compose_table_new_from_locale(xkb_ctx_, loc.c_str(), XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (compose_table_) compose_ = xkb_->xkb_compose_state_new(compose_table_, XKB_COMPOSE_STATE_NO_FLAGS);
        if (!compose_) log::info("wayland", "no compose table for the locale " + loc + "; dead keys and compose are unavailable");
    } else {
        log::info("wayland", "libxkbcommon has no compose functions; dead keys and compose are unavailable");
    }
    if (!loop_.init()) return last_os_error("eventfd failed");
    // Seat capabilities, output modes and scales.
    if (wl_display_roundtrip(dpy_) < 0) return make_error(Errc::unavailable, "the Wayland connection failed");
    if (seat_) clipboard_.attach(seat_);
    if (wl_display_roundtrip(dpy_) < 0) return make_error(Errc::unavailable, "the Wayland connection failed");
    std::string protos;
    auto have = [&](bool on, const char* name) {
        if (!on) return;
        if (!protos.empty()) protos += ' ';
        protos += name;
    };
    have(deco_, "xdg-decoration");
    have(fractional_, "fractional-scale");
    have(viewporter_, "viewporter");
    have(cursor_shape_, "cursor-shape");
    have(ti_manager_, "text-input-v3");
    have(primary_manager_, "primary-selection");
    have(activation_, "xdg-activation");
    log::info("wayland", "connected; compositor v" + std::to_string(compositor_v_) + ", seat v" + std::to_string(seat_v_) +
                             (protos.empty() ? std::string() : ", " + protos));
    return {};
}

void WlPlatform::on_global(wl_registry* r, uint32_t name, const char* iface, uint32_t v) {
    auto bind = [&](const wl_interface* i, uint32_t max) {
        return wl_registry_bind(r, name, i, std::min(v, max));
    };
    const std::string_view n(iface);
    if (n == wl_compositor_interface.name && !compositor_) {
        compositor_v_ = std::min(v, 6u);
        compositor_ = static_cast<wl_compositor*>(bind(&wl_compositor_interface, 6));
    } else if (n == wl_shm_interface.name && !shm_) {
        shm_ = static_cast<wl_shm*>(bind(&wl_shm_interface, 1));
    } else if (n == xdg_wm_base_interface.name && !wm_) {
        wm_ = static_cast<xdg_wm_base*>(bind(&xdg_wm_base_interface, 6));
        xdg_wm_base_add_listener(wm_, &kWmBase, this);
    } else if (n == wl_seat_interface.name && !seat_) {
        seat_v_ = std::min(v, 8u);
        seat_global_ = name;
        seat_ = static_cast<wl_seat*>(bind(&wl_seat_interface, 8));
        wl_seat_add_listener(seat_, &kSeat, this);
    } else if (n == wl_output_interface.name) {
        auto o = std::make_unique<Output>();
        o->global = name;
        o->o = static_cast<wl_output*>(bind(&wl_output_interface, 4));
        o->platform = this;
        wl_output_add_listener(o->o, &kOutput, o.get());
        outputs_.push_back(std::move(o));
    } else if (n == zxdg_decoration_manager_v1_interface.name && !deco_) {
        deco_ = static_cast<zxdg_decoration_manager_v1*>(bind(&zxdg_decoration_manager_v1_interface, 1));
    } else if (n == wp_fractional_scale_manager_v1_interface.name && !fractional_) {
        fractional_ = static_cast<wp_fractional_scale_manager_v1*>(bind(&wp_fractional_scale_manager_v1_interface, 1));
    } else if (n == wp_viewporter_interface.name && !viewporter_) {
        viewporter_ = static_cast<wp_viewporter*>(bind(&wp_viewporter_interface, 1));
    } else if (n == wp_cursor_shape_manager_v1_interface.name && !cursor_shape_) {
        cursor_shape_ = static_cast<wp_cursor_shape_manager_v1*>(bind(&wp_cursor_shape_manager_v1_interface, 1));
    } else if (n == xdg_activation_v1_interface.name && !activation_) {
        activation_ = static_cast<xdg_activation_v1*>(bind(&xdg_activation_v1_interface, 1));
    } else if (n == wl_data_device_manager_interface.name && !data_manager_) {
        data_manager_v_ = std::min(v, 3u);
        data_manager_ = static_cast<wl_data_device_manager*>(bind(&wl_data_device_manager_interface, 3));
    } else if (n == zwp_primary_selection_device_manager_v1_interface.name && !primary_manager_) {
        primary_manager_ = static_cast<zwp_primary_selection_device_manager_v1*>(
            bind(&zwp_primary_selection_device_manager_v1_interface, 1));
    } else if (n == zwp_text_input_manager_v3_interface.name && !ti_manager_) {
        ti_manager_ = static_cast<zwp_text_input_manager_v3*>(bind(&zwp_text_input_manager_v3_interface, 1));
    }
}

void WlPlatform::on_global_remove(uint32_t name) {
    for (auto it = outputs_.begin(); it != outputs_.end(); ++it) {
        if ((*it)->global != name) continue;
        wl_output* o = (*it)->o;
        for (auto& [s, w] : windows_) w->on_surface_leave(o);
        if (wl_output_get_version(o) >= 3) wl_output_release(o);
        else wl_output_destroy(o);
        outputs_.erase(it);
        return;
    }
    if (name == seat_global_) log::warn("wayland", "the seat went away; input stops");
}

const Output* WlPlatform::output(wl_output* o) const {
    for (const auto& out : outputs_)
        if (out->o == o) return out.get();
    return nullptr;
}

void WlPlatform::on_output_done(Output& o) {
    std::vector<WlWindow*> ws;
    for (auto& [s, w] : windows_) ws.push_back(w);
    for (WlWindow* w : ws) w->on_surface_enter(nullptr);   // re-evaluates the integer scale
    (void)o;
}

void WlPlatform::on_seat_caps(uint32_t caps) {
    const bool kb = caps & WL_SEAT_CAPABILITY_KEYBOARD, ptr = caps & WL_SEAT_CAPABILITY_POINTER;
    if (kb && !keyboard_) {
        keyboard_ = wl_seat_get_keyboard(seat_);
        wl_keyboard_add_listener(keyboard_, &kKeyboard, this);
    } else if (!kb && keyboard_) {
        if (kb_focus_) kb_leave(kb_focus_->surface());
        if (seat_v_ >= 3) wl_keyboard_release(keyboard_);
        else wl_keyboard_destroy(keyboard_);
        keyboard_ = nullptr;
    }
    if (ptr && !pointer_) {
        pointer_ = wl_seat_get_pointer(seat_);
        wl_pointer_add_listener(pointer_, &kPointer, this);
        if (cursor_shape_) shape_device_ = wp_cursor_shape_manager_v1_get_pointer(cursor_shape_, pointer_);
    } else if (!ptr && pointer_) {
        if (shape_device_) wp_cursor_shape_device_v1_destroy(shape_device_);
        shape_device_ = nullptr;
        if (seat_v_ >= 3) wl_pointer_release(pointer_);
        else wl_pointer_destroy(pointer_);
        pointer_ = nullptr;
        ptr_focus_ = nullptr;
    }
    if (ti_manager_ && !ti_) {
        ti_ = zwp_text_input_manager_v3_get_text_input(ti_manager_, seat_);
        zwp_text_input_v3_add_listener(ti_, &kTextInput, this);
    }
}

void WlPlatform::register_window(wl_surface* s, WlWindow* w) { windows_[s] = w; }

void WlPlatform::unregister_window(wl_surface* s) { windows_.erase(s); }

WlWindow* WlPlatform::window_of(wl_surface* s) const {
    auto it = windows_.find(s);
    return it == windows_.end() ? nullptr : it->second;
}

void WlPlatform::forget(WlWindow* w) {
    if (kb_focus_ == w) {
        kb_focus_ = nullptr;
        stop_repeat();
    }
    if (ptr_focus_ == w) ptr_focus_ = nullptr;
    if (ti_focus_ == w) {
        ti_focus_ = nullptr;
        if (ti_ && ti_enabled_) {
            zwp_text_input_v3_disable(ti_);
            zwp_text_input_v3_commit(ti_);
            ++ti_commits_;
            ti_enabled_ = false;
        }
    }
    if (dnd_window_ == w) dnd_window_ = nullptr;
}

void WlPlatform::flush() {
    if (dpy_) wl_display_flush(dpy_);
}

void WlPlatform::dispatch_pending() {
    if (wl_display_dispatch_pending(dpy_) < 0) check_connection();
}

void WlPlatform::check_connection() {
    const int err = wl_display_get_error(dpy_);
    if (!err) return;
    std::string why = std::strerror(err);
    if (err == EPROTO) {
        const wl_interface* iface = nullptr;
        uint32_t id = 0;
        const uint32_t code = wl_display_get_protocol_error(dpy_, &iface, &id);
        why = "protocol error " + std::to_string(code) + " on " + (iface ? iface->name : "?") + "#" + std::to_string(id);
    }
    // The compositor went away or dropped us: sessions keep running in their hosts.
    log::error("wayland", "display connection lost: " + why);
    std::_Exit(4);
}

// ---------------------------------------------------------------- keyboard

void WlPlatform::kb_keymap(uint32_t format, int32_t fd, uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        log::warn("wayland", "cannot map the keymap");
        return;
    }
    // The string is NUL-terminated within `size`.
    xkb_keymap* km = xkb_->xkb_keymap_new_from_string(xkb_ctx_, static_cast<const char*>(map), XKB_KEYMAP_FORMAT_TEXT_V1,
                                                      XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) {
        log::warn("wayland", "the compositor's keymap does not compile");
        return;
    }
    xkb_state* st = xkb_->xkb_state_new(km);
    if (!st) {
        xkb_->xkb_keymap_unref(km);
        return;
    }
    if (state_) xkb_->xkb_state_unref(state_);
    if (keymap_) xkb_->xkb_keymap_unref(keymap_);
    keymap_ = km;
    state_ = st;
    mod_shift_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_SHIFT);
    mod_lock_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_CAPS);
    mod_ctrl_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_CTRL);
    mod_alt_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_ALT);
    mod_num_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_NUM);
    mod_super_ = xkb_->xkb_keymap_mod_get_index(km, XKB_MOD_NAME_LOGO);
    mod_level3_ = xkb_->xkb_keymap_mod_get_index(km, "Mod5");
}

void WlPlatform::kb_enter(uint32_t serial, wl_surface* s) {
    last_serial_ = serial;
    WlWindow* w = window_of(s);
    if (!w) return;
    kb_focus_ = w;
    sides_ = 0;
    w->focus(true);
}

void WlPlatform::kb_leave(wl_surface* s) {
    WlWindow* w = window_of(s);
    stop_repeat();
    sides_ = 0;
    if (compose_) xkb_->xkb_compose_state_reset(compose_);
    if (w && w == kb_focus_) {
        kb_focus_ = nullptr;
        w->focus(false);
    }
}

uint16_t WlPlatform::mods_now() const {
    if (!state_) return sides_;
    auto on = [&](uint32_t idx) {
        return idx != XKB_MOD_INVALID && xkb_->xkb_state_mod_index_is_active(state_, idx, XKB_STATE_MODS_EFFECTIVE) > 0;
    };
    // The X11 core state bits, so that both backends share one mapping.
    uint32_t x = 0;
    if (on(mod_shift_)) x |= 1;
    if (on(mod_lock_)) x |= 2;
    if (on(mod_ctrl_)) x |= 4;
    if (on(mod_alt_)) x |= 8;
    if (on(mod_num_)) x |= 16;
    if (on(mod_super_)) x |= 64;
    if (on(mod_level3_)) x |= 128;
    return detail::mods_from_x11_state(x, sides_);
}

char32_t WlPlatform::logical_key(uint32_t kc) const {
    if (!keymap_) return 0;
    auto base = [&](xkb_layout_index_t layout) -> char32_t {
        const xkb_keysym_t* syms = nullptr;
        const int n = xkb_->xkb_keymap_key_get_syms_by_level(keymap_, kc, layout, 0, &syms);
        if (n < 1 || !syms) return 0;
        return static_cast<char32_t>(xkb_->xkb_keysym_to_utf32(syms[0]));
    };
    const xkb_layout_index_t cur = state_ ? xkb_->xkb_state_key_get_layout(state_, kc) : 0;
    char32_t c = base(cur == XKB_LAYOUT_INVALID ? 0 : cur);
    // A non-Latin letter: the first installed Latin layout's key, so that ctrl+c works with a
    // Russian layout.
    if (c >= 0x80) {
        const xkb_layout_index_t n = xkb_->xkb_keymap_num_layouts(keymap_);
        for (xkb_layout_index_t l = 0; l < n; ++l) {
            const char32_t o = base(l);
            if (o > 0x20 && o < 0x80) {
                c = o;
                break;
            }
        }
    }
    return detail::ascii_lower(c);
}

std::u8string WlPlatform::compose_text(uint32_t kc, bool& composing) {
    composing = false;
    const xkb_keysym_t sym = xkb_->xkb_state_key_get_one_sym(state_, kc);
    if (compose_ && sym != XKB_KEY_NoSymbol) {
        if (xkb_->xkb_compose_state_feed(compose_, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
            switch (xkb_->xkb_compose_state_get_status(compose_)) {
                case XKB_COMPOSE_COMPOSING: composing = true; return {};
                case XKB_COMPOSE_COMPOSED: {
                    char buf[64];
                    const int n = xkb_->xkb_compose_state_get_utf8(compose_, buf, sizeof buf);
                    xkb_->xkb_compose_state_reset(compose_);
                    if (n > 0) return u8(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof buf - 1)));
                    return {};
                }
                case XKB_COMPOSE_CANCELLED: xkb_->xkb_compose_state_reset(compose_); return {};
                case XKB_COMPOSE_NOTHING: break;
            }
        }
    }
    char buf[64];
    const int n = xkb_->xkb_state_key_get_utf8(state_, kc, buf, sizeof buf);
    if (n <= 0) return {};
    return u8(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof buf - 1)));
}

void WlPlatform::key_event(uint32_t code, bool press, bool repeat) {
    if (!kb_focus_ || !state_) return;
    const uint32_t kc = code + 8;   // xkb keycodes are evdev codes plus 8
    KeyEvent k;
    k.key = detail::key_from_evdev(code);
    k.native_code = kc;
    k.action = !press ? KeyAction::release : (repeat ? KeyAction::repeat : KeyAction::press);
    if (!repeat) sides_ = detail::update_side_mods(sides_, k.key, press);
    k.mods = mods_now();
    // The xkb state is from before the event: apply the modifier key itself (as X11).
    if (const uint16_t side = detail::side_mod_of(k.key)) {
        if (press) {
            k.mods = static_cast<uint16_t>(k.mods | side | detail::generic_from_sides(side));
        } else {
            const auto rest = static_cast<uint16_t>(k.mods & ~side & ~detail::generic_from_sides(side));
            k.mods = static_cast<uint16_t>(rest | detail::generic_from_sides(static_cast<uint16_t>(rest & 0xFF00)));
        }
    }
    k.logical = logical_key(kc);
    if (press) {
        bool composing = false;
        std::u8string text;
        if (repeat) {
            char buf[64];
            const int n = xkb_->xkb_state_key_get_utf8(state_, kc, buf, sizeof buf);
            if (n > 0) text = u8(std::string_view(buf, std::min(static_cast<size_t>(n), sizeof buf - 1)));
        } else {
            text = compose_text(kc, composing);
        }
        k.composing = composing;
        k.text = filter_text(text);
    }
    kb_focus_->key(k);
}

void WlPlatform::kb_key(uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    last_serial_ = serial;
    const bool press = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    if (press) {
        stop_repeat();
        key_event(key, true, false);
        if (keymap_ && xkb_->xkb_keymap_key_repeats(keymap_, key + 8)) arm_repeat(key);
    } else {
        if (repeat_code_ == key) stop_repeat();
        key_event(key, false, false);
    }
}

void WlPlatform::kb_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    if (state_) xkb_->xkb_state_update_mask(state_, depressed, latched, locked, 0, 0, group);
}

void WlPlatform::kb_repeat_info(int32_t rate, int32_t delay) {
    repeat_rate_ = rate;
    repeat_delay_ = delay;
}

void WlPlatform::arm_repeat(uint32_t code) {
    if (repeat_rate_ <= 0) return;   // the compositor turned repeat off
    repeat_code_ = code;
    repeat_timer_ = loop_.add_timer(Clock::now() + std::chrono::milliseconds(std::max(repeat_delay_, 1)), [this, code] {
        repeat_timer_ = 0;
        if (repeat_code_ == code) repeat_tick(code);
    });
}

void WlPlatform::repeat_tick(uint32_t code) {
    key_event(code, true, true);   // the listener may stop the repeat (focus change, close)
    if (repeat_code_ != code || repeat_timer_) return;
    const auto interval = std::chrono::microseconds(1'000'000 / std::max(repeat_rate_, 1));
    repeat_timer_ = loop_.add_timer(Clock::now() + interval, [this, code] {
        repeat_timer_ = 0;
        if (repeat_code_ == code) repeat_tick(code);
    });
}

void WlPlatform::stop_repeat() {
    if (repeat_timer_) loop_.cancel_timer(repeat_timer_);
    repeat_timer_ = 0;
    repeat_code_ = 0;
}

// ---------------------------------------------------------------- pointer

void WlPlatform::ptr_enter(uint32_t serial, wl_surface* s, double x, double y) {
    ptr_serial_ = serial;
    last_serial_ = serial;
    ptr_focus_ = window_of(s);
    ptr_pos_ = DipPoint{static_cast<float>(x), static_cast<float>(y)};
    apply_cursor();
    if (ptr_focus_) ptr_focus_->pointer_enter(ptr_pos_);
}

void WlPlatform::ptr_leave(wl_surface* s) {
    WlWindow* w = window_of(s);
    if (w && w == ptr_focus_) {
        ptr_focus_ = nullptr;
        w->pointer_leave();
    }
}

void WlPlatform::ptr_motion(uint32_t, double x, double y) {
    ptr_pos_ = DipPoint{static_cast<float>(x), static_cast<float>(y)};
    if (ptr_focus_) ptr_focus_->pointer_motion(ptr_pos_, mods_now());
}

void WlPlatform::ptr_button(uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    last_serial_ = serial;
    if (ptr_focus_) ptr_focus_->pointer_button(time, button, state == WL_POINTER_BUTTON_STATE_PRESSED, mods_now());
}

void WlPlatform::ptr_axis(uint32_t axis, double value) {
    if (axis > 1) return;
    axis_.value[axis] += value;
    axis_.has_value[axis] = true;
    if (seat_v_ < 5) ptr_frame();   // no frame events before seat 5
}

void WlPlatform::ptr_axis_source(uint32_t source) {
    using S = detail::AxisFrame::Source;
    switch (source) {
        case WL_POINTER_AXIS_SOURCE_WHEEL: axis_.source = S::wheel; break;
        case WL_POINTER_AXIS_SOURCE_FINGER: axis_.source = S::finger; break;
        case WL_POINTER_AXIS_SOURCE_CONTINUOUS: axis_.source = S::continuous; break;
        default: axis_.source = S::wheel_tilt; break;
    }
}

void WlPlatform::ptr_axis_stop(uint32_t axis) {
    if (axis <= 1) axis_.stop[axis] = true;
}

void WlPlatform::ptr_axis_discrete(uint32_t axis, int32_t discrete) {
    if (axis <= 1) axis_.discrete[axis] += discrete;
}

void WlPlatform::ptr_axis_value120(uint32_t axis, int32_t v120) {
    if (axis <= 1) axis_.v120[axis] += v120;
}

void WlPlatform::ptr_frame() {
    if (axis_.empty()) return;
    const detail::AxisFrame f = axis_;
    axis_.clear();
    if (!ptr_focus_) return;
    if (auto s = detail::scroll_from_axis_frame(f, seat_v_, scroll_gesture_)) {
        s->pos = ptr_pos_;
        s->mods = mods_now();
        ptr_focus_->scroll(*s);
    }
}

void WlPlatform::cursor_changed(WlWindow* w) {
    if (w == ptr_focus_) apply_cursor();
}

void WlPlatform::apply_cursor() {
    if (!pointer_ || !ptr_focus_) return;
    const CursorShape c = ptr_focus_->cursor();
    if (c == CursorShape::hidden) {
        wl_pointer_set_cursor(pointer_, ptr_serial_, nullptr, 0, 0);
        return;
    }
    if (shape_device_) {
        wp_cursor_shape_device_v1_set_shape(shape_device_, ptr_serial_, detail::cursor_shape_value(c));
        return;
    }
    if (!wl::cursor_available()) return;   // the compositor's cursor stays
    const int32_t scale = std::max(1, static_cast<int32_t>(std::ceil(ptr_focus_->scale())));
    if (!cursor_theme_ || cursor_theme_scale_ != scale) {
        if (cursor_theme_) wl_cursor_theme_destroy(cursor_theme_);
        int size = 24;
        if (const char* s = std::getenv("XCURSOR_SIZE"); s && *s) size = std::clamp(std::atoi(s), 8, 256);
        const char* theme = std::getenv("XCURSOR_THEME");
        cursor_theme_ = wl_cursor_theme_load(theme && *theme ? theme : nullptr, size * scale, shm_);
        cursor_theme_scale_ = scale;
    }
    if (!cursor_theme_) return;
    wl_cursor* cur = nullptr;
    for (std::string_view name : detail::cursor_theme_names(c)) {
        cur = wl_cursor_theme_get_cursor(cursor_theme_, std::string(name).c_str());
        if (cur) break;
    }
    if (!cur || cur->image_count == 0) return;
    wl_cursor_image* img = cur->images[0];
    wl_buffer* buf = wl_cursor_image_get_buffer(img);
    if (!buf) return;
    if (!cursor_surface_) cursor_surface_ = wl_compositor_create_surface(compositor_);
    wl_surface_attach(cursor_surface_, buf, 0, 0);
    if (compositor_v_ >= 3) wl_surface_set_buffer_scale(cursor_surface_, scale);
    wl_surface_damage(cursor_surface_, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(cursor_surface_);
    wl_pointer_set_cursor(pointer_, ptr_serial_, cursor_surface_, static_cast<int32_t>(img->hotspot_x) / scale,
                          static_cast<int32_t>(img->hotspot_y) / scale);
}

void WlPlatform::begin_move(xdg_toplevel* t) {
    if (seat_) xdg_toplevel_move(t, seat_, last_serial_);
    reset_after_grab();
}

void WlPlatform::begin_resize(xdg_toplevel* t, uint32_t edge) {
    if (seat_) xdg_toplevel_resize(t, seat_, last_serial_, edge);
    reset_after_grab();
}

void WlPlatform::window_menu(xdg_toplevel* t, DipPoint at) {
    if (seat_) xdg_toplevel_show_window_menu(t, seat_, last_serial_, static_cast<int32_t>(at.x), static_cast<int32_t>(at.y));
}

void WlPlatform::reset_after_grab() {
    // The compositor owns the pointer until the button goes up; we never see that release.
    scroll_gesture_ = false;
}

// ---------------------------------------------------------------- text input v3

void WlPlatform::ti_enter(wl_surface* s) {
    ti_focus_ = window_of(s);
    ime_apply();
}

void WlPlatform::ti_leave(wl_surface* s) {
    WlWindow* w = window_of(s);
    if (ti_ && ti_enabled_) {
        zwp_text_input_v3_disable(ti_);
        zwp_text_input_v3_commit(ti_);
        ++ti_commits_;
        ti_enabled_ = false;
    }
    if (w && ti_composing_) w->composition(Composition{});
    ti_composing_ = false;
    if (w == ti_focus_) ti_focus_ = nullptr;
}

void WlPlatform::ime_changed(WlWindow* w) {
    if (w == ti_focus_) ime_apply();
}

void WlPlatform::ime_apply() {
    if (!ti_ || !ti_focus_) return;
    if (ti_focus_->ime_enabled()) {
        // enable resets the input method's state: only when it was off; caret moves only send
        // the rectangle.
        if (!ti_enabled_) {
            zwp_text_input_v3_enable(ti_);
            zwp_text_input_v3_set_content_type(ti_, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                                               ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL);
        }
        const DipRect r = ti_focus_->caret();
        zwp_text_input_v3_set_cursor_rectangle(ti_, static_cast<int32_t>(r.x), static_cast<int32_t>(r.y),
                                               std::max(1, static_cast<int32_t>(r.w)), std::max(1, static_cast<int32_t>(r.h)));
        ti_enabled_ = true;
    } else {
        if (!ti_enabled_) return;
        zwp_text_input_v3_disable(ti_);
        ti_enabled_ = false;
    }
    zwp_text_input_v3_commit(ti_);
    ++ti_commits_;
}

void WlPlatform::ti_preedit(const char* text, int32_t begin, int32_t end) {
    ti_preedit_text_ = text ? std::string(text) : std::string();
    ti_preedit_begin_ = begin;
    ti_preedit_end_ = end;
}

void WlPlatform::ti_commit(const char* text) { ti_commit_text_ = text ? std::string(text) : std::string(); }

void WlPlatform::ti_done(uint32_t) {
    // Applied in the protocol's order: the old preedit goes, the commit is inserted, the new
    // preedit is shown.
    WlWindow* w = ti_focus_;
    std::optional<std::string> commit = std::move(ti_commit_text_);
    std::optional<std::string> pre = std::move(ti_preedit_text_);
    ti_commit_text_.reset();
    ti_preedit_text_.reset();
    if (!w) return;
    const bool had = ti_composing_;
    const bool has = pre && !pre->empty();
    if (had && !has) {
        ti_composing_ = false;
        w->composition(Composition{});
    }
    if (commit && !commit->empty()) w->text(filter_text(u8(*commit)));
    if (has) {
        Composition c;
        c.text = u8(*pre);
        c.caret = static_cast<uint32_t>(std::clamp<int32_t>(ti_preedit_begin_ < 0 ? static_cast<int32_t>(pre->size()) : ti_preedit_begin_, 0,
                                                            static_cast<int32_t>(pre->size())));
        if (ti_preedit_begin_ >= 0 && ti_preedit_end_ > ti_preedit_begin_)
            c.segments.push_back(Composition::Segment{static_cast<uint32_t>(ti_preedit_begin_),
                                                      static_cast<uint32_t>(std::min<int32_t>(ti_preedit_end_, static_cast<int32_t>(pre->size()))),
                                                      true});
        ti_composing_ = true;
        w->composition(c);
    }
}

// ---------------------------------------------------------------- drag and drop

void WlPlatform::dnd_enter(uint32_t serial, wl_surface* s, double x, double y, wl_data_offer* o) {
    dnd_serial_ = serial;
    dnd_window_ = window_of(s);
    dnd_offer_ = o ? clipboard_.find(o) : nullptr;
    dnd_pos_ = DipPoint{static_cast<float>(x), static_cast<float>(y)};
    dnd_paths_ = dnd_offer_ && detail::offers_uri_list(dnd_offer_->mimes);
    dnd_status();
}

void WlPlatform::dnd_status() {
    if (!dnd_offer_ || !dnd_offer_->data) return;
    const bool text = !detail::pick_text_mime(dnd_offer_->mimes).empty();
    dnd_accept_ = false;
    if (dnd_window_ && (dnd_paths_ || text)) {
        DragOverEvent d;
        d.pos = dnd_pos_;
        d.has_paths = dnd_paths_;
        d.has_text = !dnd_paths_ && text;
        d.mods = mods_now();
        dnd_accept_ = dnd_window_->drag_over(d) == DropEffect::copy;
    }
    const std::string mime = !dnd_accept_ ? std::string()
                             : dnd_paths_ ? std::string("text/uri-list")
                                          : std::string(detail::pick_text_mime(dnd_offer_->mimes));
    wl_data_offer_accept(dnd_offer_->data, dnd_serial_, dnd_accept_ ? mime.c_str() : nullptr);
    if (data_manager_v_ >= 3) {
        const uint32_t copy = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        wl_data_offer_set_actions(dnd_offer_->data, dnd_accept_ ? copy : 0, dnd_accept_ ? copy : 0);
    }
}

void WlPlatform::dnd_motion(double x, double y) {
    dnd_pos_ = DipPoint{static_cast<float>(x), static_cast<float>(y)};
    dnd_status();
}

void WlPlatform::dnd_leave() {
    if (dnd_offer_) clipboard_.drop_offer(dnd_offer_);
    dnd_offer_ = nullptr;
    dnd_window_ = nullptr;
}

void WlPlatform::dnd_drop() {
    Offer* o = dnd_offer_;
    WlWindow* w = dnd_window_;
    dnd_offer_ = nullptr;   // leave() follows; the offer lives until the data is read
    dnd_window_ = nullptr;
    if (!o) return;
    if (!dnd_accept_ || !w) {
        clipboard_.drop_offer(o);
        return;
    }
    const bool paths = dnd_paths_;
    const std::string mime = paths ? std::string("text/uri-list") : std::string(detail::pick_text_mime(o->mimes));
    const DipPoint pos = dnd_pos_;
    wl_surface* ws = w->surface();
    clipboard_.receive(o, mime, [this, o, ws, pos, paths](Result<std::string> r) {
        if (data_manager_v_ >= 3 && o->data) wl_data_offer_finish(o->data);
        clipboard_.drop_offer(o);
        WlWindow* target = window_of(ws);   // the window may have closed meanwhile
        if (!r || !target) return;
        DropEvent e;
        e.pos = pos;
        if (paths) {
            for (std::string& p : detail::paths_from_uri_list(*r)) e.paths.emplace_back(std::u8string(p.begin(), p.end()));
        } else {
            e.text = u8(*r);
        }
        if (!e.paths.empty() || !e.text.empty()) target->drop(e);
    });
}

// ---------------------------------------------------------------- screens, windows

std::optional<ScreenArea> WlPlatform::screen_area(ScreenPick) const {
    // Wayland has no global coordinates and no work area: the first output's size in logical
    // pixels, origin 0.
    const Output* o = outputs_.empty() ? nullptr : outputs_.front().get();
    if (!o || o->mode_w <= 0 || o->mode_h <= 0) return std::nullopt;
    const float s = static_cast<float>(std::max(o->scale, 1));
    ScreenArea a;
    a.scale = s;
    a.area = DipRect{0, 0, static_cast<float>(o->mode_w) / s, static_cast<float>(o->mode_h) / s};
    a.key = "wayland:" + (o->name.empty() ? std::to_string(o->global) : o->name) + "@" + std::to_string(o->mode_w) + "x" +
            std::to_string(o->mode_h);
    return a;
}

Result<std::unique_ptr<IWindow>> WlPlatform::create_window(const WindowDesc& d, IWindowListener& l) {
    auto w = std::make_unique<WlWindow>(*this, l);
    if (auto r = w->init(d); !r) return Unexpected(r.error());
    return std::unique_ptr<IWindow>(std::move(w));
}

Result<std::unique_ptr<IPlatform>> create_wayland_platform(const PlatformOptions& opts) {
    std::string why;
    if (!wl::load(&why)) return make_error(Errc::unavailable, why);
    const xkb::Api* x = xkb::api(&why);
    if (!x) return make_error(Errc::unavailable, why);
    auto p = std::make_unique<WlPlatform>(opts, x);
    if (auto r = p->init(); !r) return Unexpected(r.error());
    return std::unique_ptr<IPlatform>(std::move(p));
}

}  // namespace kt::platform::wayland
