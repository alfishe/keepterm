// The tab switcher: shown while Recent Tab (Ctrl+Tab) is held, a row of cards, one per tab in
// the order Recent Tab goes through (the current tab first). Each card shows the tab's panes as
// in the window, every pane a thumbnail of its screen (its last rows when they do not fit), then
// the tab's title and a line with its project, what runs and its memory. The window decides when
// it opens, which card is selected and what a pick does; the widget draws and reports clicks.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "ui/widget.h"
#include "ui/workspace_view.h"
#include "ui/workspace_widgets.h"

namespace kt::ui {

struct SwitcherCard {
    TabKey tab = 0;
    std::string title;
    std::string detail;            // "keepterm · claude · 612 MB"
    TagColor color;                // the tab's color, else its project's
    bool asleep = false;           // its focused pane's agent sleeps
    std::vector<PaneRect> panes;   // laid out in `area` (the window's terminal area, DIP)
};

// The cards of `order` from a workspace snapshot; `area`: the size the panes are laid out in.
std::vector<SwitcherCard> switcher_cards(const IWorkspaceView& view, const std::vector<TabKey>& order, Size area,
                                         uint64_t now_unix_s);

class TabSwitcher final : public Widget {
public:
    // `host` draws the thumbnails (the main view's terminals); `hints`: key cap and what it does.
    TabSwitcher(ITerminalHost& host, std::vector<SwitcherCard> cards, Size area, size_t selected,
                std::vector<std::pair<std::string, std::string>> hints, std::function<void(size_t)> pick);

    size_t count() const { return cards_.size(); }
    size_t selected() const { return selected_; }
    void set_selected(size_t i);
    // The tabs changed while it shows (one closed, a pane split or closed, a title or the
    // memory moved, the window resized): new cards. The selection stays on its tab while that
    // tab is still there. False when nothing changed.
    bool set_cards(std::vector<SwitcherCard> cards, Size area);
    // The cards that fit the window: the first one shown and how many.
    size_t first_shown() const { return first_; }
    size_t shown_count() const { return shown_; }

    Size measure(const Constraints&) override;
    void arrange(const Rect&) override;
    void paint(PaintContext&) const override;
    bool paint_external(Compositor&) override;
    void paint_over(PaintContext&) const override;
    EventResult on_pointer(PointerEvent&) override;
    std::string describe() const override;

    // Geometry (DIP, local), for tests.
    Rect card_rect(size_t i) const;    // the thumbnail of card i; empty when not shown
    Rect panel_rect() const;

private:
    void fit(float window_w);
    size_t card_at(Vec2 local) const;

    ITerminalHost& host_;
    std::vector<SwitcherCard> cards_;
    Size area_;
    size_t selected_ = 0;
    std::vector<std::pair<std::string, std::string>> hints_;
    std::function<void(size_t)> pick_;
    // Layout.
    float card_w_ = 200, thumb_h_ = 140;
    size_t first_ = 0, shown_ = 0;
    float window_w_ = 0;
};

}  // namespace kt::ui
