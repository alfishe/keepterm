#include "ui/window_frame.h"

#include <utility>

#include "ui/icons.h"
#include "ui/widgets.h"

namespace kt::ui {

namespace {
constexpr float kButton = 28.0f, kGap = 2.0f;
constexpr float kButtonsWidth = 3 * kButton + 2 * kGap;
}  // namespace

std::unique_ptr<Widget> window_buttons(std::function<void(WindowAction)> act) {
    auto r = row("window_buttons", kGap);
    r->style().align_items = LayoutStyle::Align::Center;
    r->style().shrink = 0;
    auto shared = std::make_shared<std::function<void(WindowAction)>>(std::move(act));
    struct B {
        Icon icon;
        const char* tip;
        const char* id;
        WindowAction a;
    };
    for (const B& b : {B{Icon::minimize, "Minimize", "win_minimize", WindowAction::minimize},
                       B{Icon::maximize, "Maximize", "win_maximize", WindowAction::maximize},
                       B{Icon::close, "Close", "win_close", WindowAction::close}}) {
        r->add(Button::icon_button(b.icon, std::string(tr(b.tip)), [shared, a = b.a] {
            if (*shared) (*shared)(a);
        }, b.id, kButton));
    }
    return r;
}

CsdBar::CsdBar(std::string title, std::function<void(WindowAction)> act) : Widget("csd_bar") {
    style().dir = LayoutStyle::Dir::Row;
    style().align_items = LayoutStyle::Align::Center;
    style().height = kHeight;
    style().shrink = 0;
    style().padding = Insets{8, 0, 6, 0};
    // As wide as the buttons, so that the title sits in the middle of the window.
    auto lead = std::make_unique<Widget>("lead");
    lead->style().width = kButtonsWidth;
    lead->style().shrink = 0;
    lead->set_hit_testable(false);
    add_child(std::move(lead));
    add(spacer());
    title_ = &emplace<Label>(std::move(title), TextStyle::body_bold, Tone::normal, "title");
    title_->set_elide(Label::Elide::end);
    title_->style().shrink = 1;
    title_->style().min_w = 0;
    title_->set_hit_testable(false);
    add(spacer());
    buttons_ = &add(window_buttons(std::move(act)));
}

void CsdBar::set_title(std::string t) { title_->set_text(std::move(t)); }

bool CsdBar::is_caption(Vec2 local) const {
    if (!local_bounds().contains(local)) return false;
    // The buttons' row has gaps: only the buttons themselves are not caption.
    const Rect bf = buttons_->frame();
    for (const auto& c : buttons_->children()) {
        const Rect f = c->frame();
        if (Rect{bf.x + f.x, bf.y + f.y, f.w, f.h}.contains(local)) return false;
    }
    return true;
}

void CsdBar::paint(PaintContext& p) const {
    const Rect b = local_bounds();
    p.dl.rect(b, p.theme.bg);
    p.dl.hairline(Rect{0, b.h - 1, b.w, 1}, p.theme.border);
}

platform::HitArea frame_hit(platform::DipPoint p, platform::DipSize s, bool on_caption, const FrameHitOptions& o) {
    using platform::HitArea;
    if (o.resizable) {
        const bool left = p.x < o.band, right = p.x >= s.w - o.band, bottom = p.y >= s.h - o.band, top = p.y < o.band;
        if (bottom && p.x < o.corner) return HitArea::resize_sw;
        if (bottom && p.x >= s.w - o.corner) return HitArea::resize_se;
        if (top && p.x < o.corner) return HitArea::resize_nw;
        if (top && p.x >= s.w - o.corner) return HitArea::resize_ne;
        if (left) return HitArea::resize_w;
        if (right) return HitArea::resize_e;
        if (bottom) return HitArea::resize_s;
        if (top) return o.top_moves ? HitArea::caption : HitArea::resize_n;
    }
    return on_caption ? HitArea::caption : HitArea::client;
}

platform::CursorShape frame_cursor(platform::HitArea a) {
    using platform::CursorShape, platform::HitArea;
    switch (a) {
        case HitArea::resize_e: return CursorShape::frame_e;
        case HitArea::resize_w: return CursorShape::frame_w;
        case HitArea::resize_n: return CursorShape::frame_n;
        case HitArea::resize_s: return CursorShape::frame_s;
        case HitArea::resize_ne: return CursorShape::frame_ne;
        case HitArea::resize_sw: return CursorShape::frame_sw;
        case HitArea::resize_nw: return CursorShape::frame_nw;
        case HitArea::resize_se: return CursorShape::frame_se;
        default: return CursorShape::arrow;
    }
}

}  // namespace kt::ui
