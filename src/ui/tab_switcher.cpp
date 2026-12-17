#include "ui/tab_switcher.h"

#include <algorithm>
#include <cmath>

namespace kt::ui {

namespace {

constexpr float kPad = 20;          // inside the panel
constexpr float kGap = 14;          // between cards
constexpr float kMinCard = 150, kMaxCard = 240;
constexpr float kLabelGap = 9;      // thumbnail to the title
constexpr float kTitleH = 18, kDetailH = 16;
constexpr float kHintGap = 14, kHintH = 22;
constexpr float kWindowMargin = 16;
constexpr float kRing = 4;          // the selection ring outside the thumbnail

const char* const kDot = " \xC2\xB7 ";

float px_round(float v, float scale) { return std::round(v * scale) / scale; }

}  // namespace

std::vector<SwitcherCard> switcher_cards(const IWorkspaceView& view, const std::vector<TabKey>& order, Size area,
                                         uint64_t now_unix_s) {
    std::vector<SwitcherCard> out;
    const WorkspaceSnapshot& s = view.snapshot();
    for (TabKey k : order) {
        const ProjectItem* owner = nullptr;
        const TabItem* t = s.tab(k, &owner);
        if (!t) continue;
        SwitcherCard c;
        c.tab = k;
        c.title = t->title.empty() ? std::string(tr("Tab")) : t->title;
        c.color = t->shown_color;
        if (t->zoomed) {
            c.panes.push_back({*t->zoomed, Rect{0, 0, area.w, area.h}});
        } else {
            std::vector<DividerRect> dividers;
            view.layout(k, Rect{0, 0, area.w, area.h}, 1, c.panes, dividers);
        }
        // The detail line: the project, what runs in the focused pane, the tab's memory.
        std::string d = owner ? (owner->scratch ? std::string(tr("Scratch")) : owner->name) : std::string();
        const PaneItem* fp = s.pane(t->focused);
        uint64_t mem = 0;
        bool mem_valid = false;
        for (PaneKey p : t->panes) {
            if (const PaneItem* pi = s.pane(p); pi && pi->res.valid) {
                mem += pi->res.memory;
                mem_valid = true;
            }
        }
        const auto add = [&](const std::string& part) {
            if (part.empty()) return;
            if (!d.empty()) d += kDot;
            d += part;
        };
        if (fp && !fp->asleep.empty()) {
            c.asleep = true;
            add(agent_title(fp->asleep));
            add(fp->asleep_since ? std::string(tr("asleep since ")) + local_when(fp->asleep_since, now_unix_s)
                                 : std::string(tr("asleep")));
        } else {
            if (fp) add(!fp->agent.empty() ? agent_title(fp->agent) : fp->process);
            if (mem_valid) add(format_bytes(mem));
        }
        c.detail = std::move(d);
        out.push_back(std::move(c));
    }
    return out;
}

TabSwitcher::TabSwitcher(ITerminalHost& host, std::vector<SwitcherCard> cards, Size area, size_t selected,
                         std::vector<std::pair<std::string, std::string>> hints, std::function<void(size_t)> pick)
    : Widget("tab_switcher"),
      host_(host),
      cards_(std::move(cards)),
      area_(area.w > 0 && area.h > 0 ? area : Size{800, 500}),
      selected_(cards_.empty() ? 0 : std::min(selected, cards_.size() - 1)),
      hints_(std::move(hints)),
      pick_(std::move(pick)) {}

void TabSwitcher::fit(float window_w) {
    window_w_ = window_w;
    const size_t n = std::max<size_t>(1, cards_.size());
    const float avail = std::max(kMinCard, window_w - 2 * kWindowMargin - 2 * kPad);
    card_w_ = std::clamp((avail - static_cast<float>(n - 1) * kGap) / static_cast<float>(n), kMinCard, kMaxCard);
    const auto fits = static_cast<size_t>(std::floor((avail + kGap) / (card_w_ + kGap)));
    shown_ = std::clamp<size_t>(fits, 1, n);
    if (cards_.empty()) shown_ = 0;
    const float aspect = area_.h / area_.w;
    thumb_h_ = std::round(card_w_ * std::clamp(aspect, 0.45f, 0.85f));
    // Keep the selected card in view.
    if (selected_ < first_) first_ = selected_;
    if (shown_ && selected_ >= first_ + shown_) first_ = selected_ + 1 - shown_;
    first_ = std::min(first_, cards_.size() - std::min(cards_.size(), shown_));
}

void TabSwitcher::set_selected(size_t i) {
    if (cards_.empty()) return;
    i = std::min(i, cards_.size() - 1);
    if (i == selected_) return;
    selected_ = i;
    fit(window_w_);
    invalidate_paint();
}

namespace {

bool same_layout(const SwitcherCard& a, const SwitcherCard& b) {
    if (a.tab != b.tab || a.panes.size() != b.panes.size()) return false;
    for (size_t i = 0; i < a.panes.size(); ++i) {
        const Rect& x = a.panes[i].r;
        const Rect& y = b.panes[i].r;
        if (a.panes[i].pane != b.panes[i].pane || x.x != y.x || x.y != y.y || x.w != y.w || x.h != y.h) return false;
    }
    return true;
}

}  // namespace

bool TabSwitcher::set_cards(std::vector<SwitcherCard> cards, Size area) {
    if (!(area.w > 0 && area.h > 0)) area = area_;
    bool layout = cards.size() != cards_.size() || area.w != area_.w || area.h != area_.h;
    bool text = false;
    for (size_t i = 0; !layout && i < cards.size(); ++i) {
        layout = !same_layout(cards[i], cards_[i]);
        text = text || cards[i].title != cards_[i].title || cards[i].detail != cards_[i].detail ||
               cards[i].color != cards_[i].color || cards[i].asleep != cards_[i].asleep;
    }
    if (!layout && !text) return false;
    const TabKey sel = selected_ < cards_.size() ? cards_[selected_].tab : 0;
    size_t next = cards.empty() ? 0 : std::min(selected_, cards.size() - 1);
    for (size_t i = 0; i < cards.size(); ++i)
        if (cards[i].tab == sel) next = i;
    cards_ = std::move(cards);
    area_ = area;
    selected_ = next;
    if (layout) {
        fit(window_w_);
        invalidate_layout();
    }
    invalidate_paint();
    return true;
}

Size TabSwitcher::measure(const Constraints& c) {
    fit(std::isfinite(c.max_w) ? c.max_w + 2 * kWindowMargin : 1200);
    const float w = static_cast<float>(shown_) * card_w_ + static_cast<float>(shown_ ? shown_ - 1 : 0) * kGap + 2 * kPad;
    const float h = kPad + thumb_h_ + kLabelGap + kTitleH + kDetailH + kHintGap + kHintH + kPad * 0.75f;
    return {w, h};
}

void TabSwitcher::arrange(const Rect& frame) { Widget::arrange(frame); }

Rect TabSwitcher::panel_rect() const { return local_bounds(); }

Rect TabSwitcher::card_rect(size_t i) const {
    if (i < first_ || i >= first_ + shown_) return {};
    const float x = kPad + static_cast<float>(i - first_) * (card_w_ + kGap);
    return Rect{x, kPad, card_w_, thumb_h_};
}

size_t TabSwitcher::card_at(Vec2 p) const {
    for (size_t i = first_; i < first_ + shown_; ++i) {
        const Rect r = card_rect(i);
        if (Rect{r.x - kGap / 2, r.y, r.w + kGap, r.h + kLabelGap + kTitleH + kDetailH}.contains(p)) return i;
    }
    return cards_.size();
}

void TabSwitcher::paint(PaintContext& p) const {
    const Theme& t = p.theme;
    const Rect b = local_bounds();
    p.dl.shadow(b.translated({0, 8}), t.radius_panel + 6, 24, t.shadow);
    p.dl.round_rect(b, t.radius_panel + 6, t.surface_raised, 1, t.border);
    const FontRole title_role = t.body_bold();
    const FontRole detail_role = t.small();
    for (size_t i = first_; i < first_ + shown_; ++i) {
        const SwitcherCard& c = cards_[i];
        const Rect r = card_rect(i);
        p.dl.rect(r, t.border);   // shows between the panes
        float y = r.bottom() + kLabelGap;
        p.dl.round_rect(Rect{r.x + 1, y + 5, 8, 8}, 4, t.tag(c.color));
        auto title = p.text.ellipsize(c.title, title_role, p.scale, r.w - 14);
        p.dl.text(title, {r.x + 14, px_round(y + (kTitleH - title->height()) / 2 + title->ascent(), p.scale)}, t.fg);
        y += kTitleH;
        if (!c.detail.empty()) {
            auto detail = p.text.ellipsize(c.detail, detail_role, p.scale, r.w - 14);
            p.dl.text(detail, {r.x + 14, px_round(y + (kDetailH - detail->height()) / 2 + detail->ascent(), p.scale)},
                      t.fg_muted);
        }
    }
    // The keys, centered under the cards.
    const float hy = b.h - kPad * 0.75f - kHintH;
    std::vector<TextRunPtr> caps, words;
    float total = 0;
    for (const auto& [cap, what] : hints_) {
        caps.push_back(cap.empty() ? nullptr : p.text.shape(cap, t.small_bold(), p.scale));
        words.push_back(p.text.shape(what, detail_role, p.scale));
        total += (caps.back() ? caps.back()->width() + 12 + 5 : 0) + words.back()->width() + 16;
    }
    float x = std::max(kPad, (b.w - (total - 16)) / 2);
    for (size_t i = 0; i < caps.size(); ++i) {
        if (caps[i]) {
            const float cw = caps[i]->width() + 12;
            p.dl.round_rect(Rect{x, hy + 1, cw, kHintH - 2}, t.radius_keycap, t.surface, 1, t.border);
            p.dl.text(caps[i], {x + 6, px_round(hy + (kHintH - caps[i]->height()) / 2 + caps[i]->ascent(), p.scale)}, t.fg);
            x += cw + 5;
        }
        p.dl.text(words[i], {x, px_round(hy + (kHintH - words[i]->height()) / 2 + words[i]->ascent(), p.scale)}, t.fg_muted);
        x += words[i]->width() + 16;
    }
}

bool TabSwitcher::paint_external(Compositor& c) {
    for (size_t i = first_; i < first_ + shown_; ++i) {
        const SwitcherCard& card = cards_[i];
        const Rect r = card_rect(i);
        const float sx = r.w / area_.w, sy = r.h / area_.h;
        const render::IRect thumb = c.snap(r.translated(c.origin));
        c.out.push_clip(thumb);
        for (const PaneRect& pr : card.panes) {
            // Scaled into the card; a hairline between panes that do not touch its edges.
            Rect q{r.x + pr.r.x * sx, r.y + pr.r.y * sy, pr.r.w * sx, pr.r.h * sy};
            constexpr float kHalf = 0.5f;
            if (q.x > r.x + kHalf) q = {q.x + kHalf, q.y, q.w - kHalf, q.h};
            if (q.right() < r.right() - kHalf) q.w -= kHalf;
            if (q.y > r.y + kHalf) q = {q.x, q.y + kHalf, q.w, q.h - kHalf};
            if (q.bottom() < r.bottom() - kHalf) q.h -= kHalf;
            const render::IRect px = c.snap(q.translated(c.origin));
            ITerminalSurface* s = host_.terminal(pr.pane);
            if (s && s->paint_thumbnail(c.out, px) && c.damage) c.damage->push_back(px);
        }
        c.out.pop_clip();
    }
    return true;
}

void TabSwitcher::paint_over(PaintContext& p) const {
    const Theme& t = p.theme;
    for (size_t i = first_; i < first_ + shown_; ++i) {
        const SwitcherCard& c = cards_[i];
        const Rect r = card_rect(i);
        if (c.asleep) {
            // The sleeping agent's card: washed out, a moon in the corner.
            p.dl.rect(r, t.bg.with_alpha(0.5f));
            const float d = 26;
            const Rect m{r.right() - d - 8, r.bottom() - d - 8, d, d};
            p.dl.round_rect(m, d / 2, t.surface_raised, 1, t.border);
            const float mr = 7;
            const Rect disc{m.x + d / 2 - mr, m.y + d / 2 - mr, 2 * mr, 2 * mr};
            p.dl.round_rect(disc, mr, Color::rgb(0xF0C878));
            p.dl.round_rect(Rect{disc.x + mr * 0.55f, disc.y - mr * 0.25f, 2 * mr, 2 * mr}, mr, t.surface_raised);
        }
        p.dl.round_rect(r, 3, Color{}, 1, t.border);
        if (i == selected_) p.dl.round_rect(r.inflate(kRing), 3 + kRing, Color{}, 2.5f, t.accent);
    }
}

EventResult TabSwitcher::on_pointer(PointerEvent& e) {
    const size_t i = card_at(e.local);
    if (e.type == PointerEvent::Type::Move) {
        if (i < cards_.size()) set_selected(i);
        return EventResult::Handled;
    }
    if (e.type == PointerEvent::Type::Press) {
        if (i < cards_.size() && pick_) pick_(i);
        return EventResult::Handled;
    }
    return EventResult::Handled;
}

std::string TabSwitcher::describe() const {
    return "tab_switcher selected=" + std::to_string(selected_) + " count=" + std::to_string(cards_.size());
}

}  // namespace kt::ui
