// Wayland window presenter of the software backend: wl_shm buffers on memfd, attached to the
// window's wl_surface with damage per rectangle. libwayland is dlopen'ed by
// kt_wayland; the buffers' release events go to a queue of their own, so that waiting for a free
// buffer never dispatches the window system's events from inside a frame.
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <vector>

#include "base/log.h"
#include "platform_gui/native_surface.h"
#include "platform_gui/wayland_api_linux.h"
#include "render/software/presenter.h"

namespace kt::render::sw {

Result<std::unique_ptr<ISoftwarePresenter>> create_wayland_presenter(const platform::NativeSurface&);

namespace {

constexpr int32_t kMaxSide = 16384;
constexpr size_t kWantBuffers = 3;   // usual depth: one shown, one queued, one drawing
constexpr size_t kMaxBuffers = 6;    // a compositor that holds buffers long gets a few more

struct Buffer {
    wl_buffer* buf = nullptr;
    int fd = -1;
    void* map = nullptr;
    size_t bytes = 0;
    bool busy = false;   // attached and not yet released by the compositor
    IRect stale;         // changed since this buffer last held the current frame
};

class WaylandPresenter final : public ISoftwarePresenter {
public:
    WaylandPresenter(wl_display* dpy, wl_surface* surface, wl_shm* shm) : dpy_(dpy), surface_(surface) {
        queue_ = wl_display_create_queue(dpy_);
        // Buffers and pools made through the wrapper deliver their events to queue_.
        shm_ = static_cast<wl_shm*>(wl_proxy_create_wrapper(shm));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(shm_), queue_);
        damage_buffer_ = wl_proxy_get_version(reinterpret_cast<wl_proxy*>(surface_)) >= 4;
    }

    ~WaylandPresenter() override {
        release_all();
        if (shm_) wl_proxy_wrapper_destroy(shm_);
        if (queue_) wl_event_queue_destroy(queue_);
    }

    PixelOrder order() const override { return PixelOrder::bgra; }

    Result<void> resize(PxSize size) override {
        if (size.w < 0 || size.h < 0) return make_error(Errc::invalid_argument, "negative surface size");
        size.w = std::min(size.w, kMaxSide);
        size.h = std::min(size.h, kMaxSide);
        release_all();
        size_ = size;
        stride_ = (size.w + 15) & ~15;   // rows on 64-byte boundaries
        return {};
    }

    Result<FrameBuffer> acquire() override {
        if (size_.w <= 0 || size_.h <= 0) return FrameBuffer{};
        if (current_ < 0) {
            auto b = pick();
            if (!b) return Unexpected<Error>(b.error());
            current_ = *b;
            Buffer& nb = *buffers_[static_cast<size_t>(current_)];
            // It holds an older frame: bring the changed part up to date from the last one.
            if (last_ >= 0 && last_ != current_ && !nb.stale.empty()) copy(*buffers_[static_cast<size_t>(last_)], nb, nb.stale);
            nb.stale = IRect{};
        }
        Buffer& b = *buffers_[static_cast<size_t>(current_)];
        return FrameBuffer{static_cast<uint32_t*>(b.map), stride_, size_};
    }

    Result<void> present(std::span<const IRect> damage) override {
        if (current_ < 0) return {};
        Buffer& b = *buffers_[static_cast<size_t>(current_)];
        const IRect bounds{0, 0, size_.w, size_.h};
        IRect all;
        wl_surface_attach(surface_, b.buf, 0, 0);
        for (IRect r : damage) {
            r = intersect(r, bounds);
            if (r.empty()) continue;
            all = unite(all, r);
            if (damage_buffer_) wl_surface_damage_buffer(surface_, r.x, r.y, r.w, r.h);
        }
        // Old compositors take damage in surface coordinates; with a viewport those are not
        // the buffer's, so the whole surface is damaged.
        if (!damage_buffer_) wl_surface_damage(surface_, 0, 0, INT32_MAX, INT32_MAX);
        b.busy = true;
        wl_surface_commit(surface_);
        wl_display_flush(dpy_);
        for (size_t i = 0; i < buffers_.size(); ++i)
            if (static_cast<int>(i) != current_) buffers_[i]->stale = unite(buffers_[i]->stale, all);
        last_ = current_;
        current_ = -1;
        return {};
    }

private:
    static void on_release(void* data, wl_buffer*) { static_cast<Buffer*>(data)->busy = false; }

    void dispatch() { wl_display_dispatch_queue_pending(dpy_, queue_); }

    // A free buffer: released ones first, then a new one up to kWantBuffers, then a short wait
    // for a release, then up to kMaxBuffers.
    Result<int> pick() {
        dispatch();
        // The frame on screen, once the compositor let it go, needs no copy at all.
        auto free_one = [&]() -> int {
            if (last_ >= 0 && !buffers_[static_cast<size_t>(last_)]->busy) return last_;
            for (size_t i = 0; i < buffers_.size(); ++i)
                if (!buffers_[i]->busy) return static_cast<int>(i);
            return -1;
        };
        if (int i = free_one(); i >= 0) return i;
        if (buffers_.size() < kWantBuffers) return add();
        wait_release(std::chrono::milliseconds(50));
        if (int i = free_one(); i >= 0) return i;
        if (buffers_.size() < kMaxBuffers) return add();
        wait_release(std::chrono::milliseconds(500));
        if (int i = free_one(); i >= 0) return i;
        return make_error(Errc::timeout, "the compositor keeps every wl_shm buffer");
    }

    void wait_release(std::chrono::milliseconds limit) {
        const auto end = std::chrono::steady_clock::now() + limit;
        const int fd = wl_display_get_fd(dpy_);
        for (;;) {
            while (wl_display_prepare_read_queue(dpy_, queue_) != 0) dispatch();
            wl_display_flush(dpy_);
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                wl_display_cancel_read(dpy_);
                return;
            }
            pollfd p{fd, POLLIN, 0};
            const int n = poll(&p, 1, static_cast<int>(left.count()));
            if (n > 0) {
                if (wl_display_read_events(dpy_) < 0) return;
            } else {
                wl_display_cancel_read(dpy_);
                if (n < 0 && errno != EINTR) return;
            }
            dispatch();
            for (const auto& x : buffers_)
                if (!x->busy) return;
        }
    }

    Result<int> add() {
        auto owned = std::make_unique<Buffer>();
        Buffer& b = *owned;
        b.bytes = static_cast<size_t>(stride_) * 4 * static_cast<size_t>(size_.h);
        b.fd = memfd_create("keepterm-wl-shm", MFD_CLOEXEC);
        if (b.fd < 0) return last_os_error("memfd_create failed");
        if (ftruncate(b.fd, static_cast<off_t>(b.bytes)) != 0) {
            close(b.fd);
            return last_os_error("ftruncate failed");
        }
        b.map = mmap(nullptr, b.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, b.fd, 0);
        if (b.map == MAP_FAILED) {
            close(b.fd);
            return last_os_error("mmap failed");
        }
        wl_shm_pool* pool = wl_shm_create_pool(shm_, b.fd, static_cast<int32_t>(b.bytes));
        // XRGB: the window is opaque, as the X11 24-bit visual.
        b.buf = wl_shm_pool_create_buffer(pool, 0, size_.w, size_.h, stride_ * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        if (!b.buf) {
            munmap(b.map, b.bytes);
            close(b.fd);
            return make_error(Errc::os_error, "wl_shm_pool.create_buffer failed");
        }
        b.stale = IRect{0, 0, size_.w, size_.h};   // never held a frame
        static const wl_buffer_listener kListener = {&WaylandPresenter::on_release};
        wl_buffer_add_listener(b.buf, &kListener, &b);
        buffers_.push_back(std::move(owned));
        return static_cast<int>(buffers_.size() - 1);
    }

    void copy(const Buffer& from, Buffer& to, IRect r) const {
        r = intersect(r, IRect{0, 0, size_.w, size_.h});
        if (r.empty()) return;
        const auto* src = static_cast<const uint32_t*>(from.map);
        auto* dst = static_cast<uint32_t*>(to.map);
        for (int32_t y = r.y; y < r.bottom(); ++y) {
            const size_t off = static_cast<size_t>(y) * static_cast<size_t>(stride_) + static_cast<size_t>(r.x);
            std::memcpy(dst + off, src + off, static_cast<size_t>(r.w) * 4);
        }
    }

    void release_all() {
        for (auto& b : buffers_) {
            if (b->buf) wl_buffer_destroy(b->buf);
            if (b->map && b->map != MAP_FAILED) munmap(b->map, b->bytes);
            if (b->fd >= 0) close(b->fd);
        }
        buffers_.clear();
        current_ = last_ = -1;
        if (dpy_) wl_display_flush(dpy_);
    }

    wl_display* dpy_;
    wl_surface* surface_;
    wl_shm* shm_ = nullptr;   // wrapper on queue_
    wl_event_queue* queue_ = nullptr;
    bool damage_buffer_ = false;
    std::vector<std::unique_ptr<Buffer>> buffers_;
    int current_ = -1;   // acquired, not yet presented
    int last_ = -1;      // the frame on screen
    PxSize size_;
    int32_t stride_ = 0;
};

}  // namespace

Result<std::unique_ptr<ISoftwarePresenter>> create_wayland_presenter(const platform::NativeSurface& s) {
    if (s.ws != platform::WindowSystem::wayland || !s.display || !s.handle || !s.shm)
        return make_error(Errc::invalid_argument, "not a Wayland surface");
    std::string why;
    if (!wl::load(&why)) return make_error(Errc::unavailable, why);
    return std::unique_ptr<ISoftwarePresenter>(std::make_unique<WaylandPresenter>(
        static_cast<wl_display*>(s.display), static_cast<wl_surface*>(s.handle), static_cast<wl_shm*>(s.shm)));
}

}  // namespace kt::render::sw
