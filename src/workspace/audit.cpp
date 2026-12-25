#include "workspace/audit.h"

#include <cstdio>
#include <set>

namespace kt::ws {

using json::Value;

namespace {

Value str(std::string_view s) { return Value::string(std::string(s)); }

Value shell_value(const ShellSpec& sh) {
    Value v = Value::object();
    v.set("program", str(sh.program));
    if (!sh.args.empty()) {
        Value a = Value::array();
        for (const auto& x : sh.args) a.push(str(x));
        v.set("args", std::move(a));
    }
    return v;
}

}  // namespace

std::string iso8601_ms(std::int64_t unix_ms) {
    std::string s = iso8601(unix_ms);   // "...:SSZ"
    const std::int64_t ms = ((unix_ms % 1000) + 1000) % 1000;
    char frac[8];
    std::snprintf(frac, sizeof frac, ".%03d", static_cast<int>(ms));
    s.insert(s.size() - 1, frac);
    return s;
}

std::string audit_file_name(std::int64_t unix_ms) {
    return "audit-" + iso8601(unix_ms).substr(0, 7) + ".jsonl";
}

AuditRead parse_audit(std::string_view text) {
    AuditRead r;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        const bool last = end == std::string_view::npos;
        if (last) end = text.size();
        const std::string_view line = text.substr(at, end - at);
        at = end + 1;
        if (line.find_first_not_of(" \t\r") == std::string_view::npos) {
            if (!line.empty()) ++r.skipped;
            continue;
        }
        Value v;
        if (!json::parse(line, v) || !v.is_object() || !v.get("event") || !v.get("event")->is_string()) {
            ++r.skipped;
            continue;
        }
        r.events.push_back(std::move(v));
    }
    return r;
}

AuditRecorder::AuditRecorder(Workspace& ws, IAuditSink& sink, IClock& clock, AuditOptions opts)
    : ws_(ws), sink_(sink), clock_(clock), opts_(std::move(opts)) {
    cache_ = build();
    sub_ = ws_.subscribe([this](std::span<const Change> c) { on_changes(c); });
}

AuditRecorder::~AuditRecorder() = default;

AuditRecorder::Cache AuditRecorder::build() const {
    Cache c;
    auto add_workspace = [&](ProjectId pid) {
        const ProjectWorkspace* w = ws_.workspace_of(pid);
        if (!w) return;
        for (const Tab& t : w->tabs) {
            TabDesc td{pid, t.title_override, t.tree.panes()};
            for (PaneId id : td.panes) {
                const Pane* p = ws_.pane(id);
                if (!p) continue;
                c.panes[id] = PaneDesc{pid, t.id, p->last_cwd, p->session.str(), p->shell, p->is_private, p->agent_resume};
            }
            c.tabs[t.id] = std::move(td);
        }
    };
    for (const Project& p : ws_.projects()) {
        c.projects[p.id] = ProjectDesc{p.name, p.path, p.shell};
        add_workspace(p.id);
    }
    for (ProjectId fixed : {kScratchProject, kQuickProject}) {
        c.projects[fixed] = ProjectDesc{ws_.display_name(fixed), {}, {}};
        add_workspace(fixed);
    }
    return c;
}

void AuditRecorder::emit(std::string_view event, Value fields) {
    if (!fields.is_object()) fields = Value::object();
    fields.set("v", Value::integer(kAuditVersion));
    fields.set("event", str(event));
    fields.set("time", str(iso8601_ms(clock_.unix_ms())));
    fields.set("pid", Value::integer(opts_.pid));
    fields.set("seq", Value::integer(static_cast<std::int64_t>(++seq_)));
    std::string line = fields.dump(false);
    line.push_back('\n');
    sink_.append(std::move(line));
}

Value AuditRecorder::project_json(const Cache& c, ProjectId id) const {
    Value v = Value::object();
    v.set("id", str(id.to_string()));
    auto it = c.projects.find(id);
    if (it != c.projects.end()) {
        v.set("name", str(it->second.name));
        if (!is_fixed_workspace(id)) v.set("path", str(it->second.path));
        if (it->second.shell) v.set("shell", shell_value(*it->second.shell));
    }
    if (id == kScratchProject) v.set("kind", str("scratch"));
    if (id == kQuickProject) v.set("kind", str("quick"));
    return v;
}

Value AuditRecorder::agent_json(PaneId id, const PaneDesc* d) const {
    auto it = agents_.find(id);
    if (it != agents_.end() && !it->second.agent.empty()) {
        const AgentSeen& a = it->second;
        Value v = Value::object();
        v.set("agent", str(a.agent));
        if (!a.session_id.empty()) v.set("session_id", str(a.session_id));
        if (!a.directory.empty()) v.set("directory", str(a.directory));
        if (!a.command.empty()) v.set("command", str(a.command));
        v.set("running", Value::boolean(a.running));
        return v;
    }
    if (d && d->stored) {
        Value v = Value::object();
        v.set("agent", str(d->stored->agent));
        v.set("session_id", str(d->stored->session_id));
        v.set("directory", str(d->stored->directory));
        Value args = Value::array();
        for (const auto& x : d->stored->arguments) args.push(str(x));
        v.set("arguments", std::move(args));
        return v;
    }
    return Value();
}

Value AuditRecorder::pane_json(const Cache& c, PaneId id) const {
    Value v = Value::object();
    v.set("id", str(id.to_string()));
    auto it = c.panes.find(id);
    const PaneDesc* d = it == c.panes.end() ? nullptr : &it->second;
    if (d) {
        v.set("cwd", str(d->cwd));
        v.set("session", str(d->session));
        if (d->shell) v.set("shell", shell_value(*d->shell));
        if (d->is_private) v.set("private", Value::boolean(true));
    }
    if (Value a = agent_json(id, d); !a.is_null()) v.set("agent", std::move(a));
    return v;
}

Value AuditRecorder::tab_json(const Cache& c, TabId id, bool with_panes) const {
    Value v = Value::object();
    v.set("id", str(id.to_string()));
    auto it = c.tabs.find(id);
    if (it == c.tabs.end()) return v;
    if (it->second.title) v.set("title", str(*it->second.title));
    if (with_panes) {
        Value panes = Value::array();
        for (PaneId p : it->second.panes) panes.push(pane_json(c, p));
        v.set("panes", std::move(panes));
    }
    return v;
}

Value AuditRecorder::where(const Cache& c, PaneId id) const {
    Value v = Value::object();
    auto it = c.panes.find(id);
    if (it != c.panes.end()) {
        v.set("project", project_json(c, it->second.project));
        v.set("tab", tab_json(c, it->second.tab, false));
    }
    v.set("pane", pane_json(c, id));
    return v;
}

void AuditRecorder::agent_gone(const Cache& c, PaneId id, std::string_view reason, bool forget) {
    auto it = agents_.find(id);
    if (it == agents_.end()) return;
    if (it->second.running) {
        Value v = where(c, id);
        if (const Value* p = v.get("pane"); p && p->get("agent")) v.set("agent", *p->get("agent"));
        v.set("reason", str(reason));
        emit("agent_ended", std::move(v));
        it->second.running = false;
    }
    if (forget) agents_.erase(it);
}

void AuditRecorder::started() {
    Value v = Value::object();
    v.set("version", str(opts_.writer.version));
    if (!opts_.writer.build.empty()) v.set("build", str(opts_.writer.build));
    emit("keepterm_started", std::move(v));
}

void AuditRecorder::start_failed(const std::string& error) {
    Value v = Value::object();
    v.set("version", str(opts_.writer.version));
    v.set("error", str(error));
    emit("keepterm_start_failed", std::move(v));
}

void AuditRecorder::quitting() {
    if (quit_) return;
    quit_ = true;
    Value v = Value::object();
    v.set("version", str(opts_.writer.version));
    emit("keepterm_quit", std::move(v));
}

void AuditRecorder::observe_agent(PaneId pane, const AgentObservation& o) {
    if (!cache_.panes.count(pane)) return;
    auto it = agents_.find(pane);
    const bool was = it != agents_.end() && it->second.running;
    if (!o.running.empty() && (!was || it->second.agent != o.running)) {
        if (was) agent_gone(cache_, pane, "exited", true);   // another agent took the pane over
        agents_[pane] = AgentSeen{o.running, {}, o.cwd, o.command, true};
        Value v = where(cache_, pane);
        Value ag = Value::object();
        ag.set("agent", str(o.running));
        if (!o.command.empty()) ag.set("command", str(o.command));
        if (!o.cwd.empty()) ag.set("directory", str(o.cwd));
        v.set("agent", std::move(ag));
        emit("agent_started", std::move(v));
        it = agents_.find(pane);
    }
    if (it == agents_.end()) return;
    AgentSeen& a = it->second;
    // The host's record names the session a respawn would resume. It is captured periodically
    // (agents.capture_interval), so right after a start it may still name the previous run's
    // session (the right one when this run resumed it); a later capture that differs is
    // reported again. The last agent_session before agent_ended is the run's session.
    if (a.running && !o.running.empty() && o.saved_agent == a.agent && !o.saved_session.empty() &&
        o.saved_session != a.session_id) {
        a.session_id = o.saved_session;
        if (!o.saved_dir.empty()) a.directory = o.saved_dir;
        Value v = where(cache_, pane);
        v.set("agent", *v.get("pane")->get("agent"));
        emit("agent_session", std::move(v));
    }
    if (o.running.empty() && a.running) {
        Value v = where(cache_, pane);
        v.set("agent", *v.get("pane")->get("agent"));
        v.set("reason", str("exited"));
        emit("agent_ended", std::move(v));
        a.running = false;   // kept: the pane's later events still name its last agent session
    }
}

void AuditRecorder::on_changes(std::span<const Change> changes) {
    bool reset = false, relevant = false;
    std::map<PaneId, std::uint32_t> removed_flags;
    struct WinEvent {
        ChangeKind kind;
        std::uint32_t fields;
        WindowId window;
    };
    std::vector<WinEvent> windows;
    for (const Change& ch : changes) {
        switch (ch.kind) {
            case ChangeKind::Reset: reset = true; break;
            case ChangeKind::PaneRemoved: removed_flags[ch.pane] |= ch.fields; relevant = true; break;
            case ChangeKind::WindowOpened:
            case ChangeKind::WindowClosed: windows.push_back({ch.kind, 0, ch.window}); break;
            case ChangeKind::WindowChanged:
                if (ch.fields & (field::kShown | field::kActiveTab)) windows.push_back({ch.kind, ch.fields, ch.window});
                break;
            case ChangeKind::ProjectAdded: case ChangeKind::ProjectRemoved: case ChangeKind::ProjectChanged:
            case ChangeKind::TabAdded: case ChangeKind::TabRemoved: case ChangeKind::TabChanged:
            case ChangeKind::TabMoved: case ChangeKind::TreeChanged: case ChangeKind::PaneAdded:
            case ChangeKind::PaneChanged:
                relevant = true;
                break;
            default: break;
        }
    }
    if (reset) {
        // A whole new model (load, repair): the new baseline; panes that are gone take their
        // agent state with them silently.
        cache_ = build();
        for (auto it = agents_.begin(); it != agents_.end();)
            it = cache_.panes.count(it->first) ? std::next(it) : agents_.erase(it);
        return;
    }
    if (relevant) {
        Cache now = build();
        const Cache& old = cache_;
        // Additions.
        for (const auto& [id, p] : now.projects)
            if (!old.projects.count(id)) {
                Value v = Value::object();
                v.set("project", project_json(now, id));
                emit("project_added", std::move(v));
            }
        std::set<PaneId> covered;
        for (const auto& [id, t] : now.tabs)
            if (!old.tabs.count(id)) {
                for (PaneId p : t.panes) covered.insert(p);
                Value v = Value::object();
                v.set("project", project_json(now, t.project));
                v.set("tab", tab_json(now, id, true));
                emit("tab_added", std::move(v));
            }
        for (const auto& [id, p] : now.panes)
            if (!old.panes.count(id) && !covered.count(id)) emit("pane_added", where(now, id));
        // Changes.
        for (const auto& [id, p] : now.projects) {
            auto o = old.projects.find(id);
            if (o == old.projects.end() || is_fixed_workspace(id)) continue;
            if (o->second.name != p.name || o->second.path != p.path) {
                Value v = Value::object();
                v.set("project", project_json(now, id));
                Value before = Value::object();
                before.set("name", str(o->second.name));
                before.set("path", str(o->second.path));
                v.set("before", std::move(before));
                emit("project_changed", std::move(v));
            }
        }
        for (const auto& [id, t] : now.tabs) {
            auto o = old.tabs.find(id);
            if (o == old.tabs.end()) continue;
            if (o->second.project != t.project) {
                Value v = Value::object();
                v.set("tab", tab_json(now, id, true));
                v.set("from", project_json(old, o->second.project));
                v.set("to", project_json(now, t.project));
                emit("tab_moved", std::move(v));
            }
            if (o->second.title != t.title) {
                Value v = Value::object();
                v.set("project", project_json(now, t.project));
                v.set("tab", tab_json(now, id, false));
                v.set("before", o->second.title ? str(*o->second.title) : Value());
                emit("tab_renamed", std::move(v));
            }
        }
        // Removals: panes of closed tabs and tabs of removed projects are listed by their parent.
        std::vector<PaneId> gone_panes;
        std::set<TabId> gone_tabs;
        std::set<ProjectId> gone_projects;
        for (const auto& [id, t] : old.tabs)
            if (!now.tabs.count(id)) gone_tabs.insert(id);
        for (const auto& [id, p] : old.projects)
            if (!now.projects.count(id)) gone_projects.insert(id);
        for (const auto& [id, p] : old.panes) {
            if (now.panes.count(id)) continue;
            const std::uint32_t f = removed_flags.count(id) ? removed_flags[id] : 0;
            const bool detached = (f & field::kDetached) != 0;
            const char* reason = gone_projects.count(p.project) ? "project_removed"
                                 : gone_tabs.count(p.tab)       ? "tab_closed"
                                                                : "pane_closed";
            if (!gone_tabs.count(p.tab)) {
                Value v = where(old, id);
                if (f & field::kExited) v.set("exited", Value::boolean(true));
                if (detached) v.set("detached", Value::boolean(true));
                emit("pane_closed", std::move(v));
            }
            // A detached pane's session (and its agent) runs on outside the workspace.
            if (!detached) agent_gone(old, id, reason, false);
            gone_panes.push_back(id);
        }
        for (TabId id : gone_tabs) {
            const TabDesc& t = old.tabs.at(id);
            if (gone_projects.count(t.project)) continue;
            Value v = Value::object();
            v.set("project", project_json(old, t.project));
            v.set("tab", tab_json(old, id, true));
            emit("tab_closed", std::move(v));
        }
        for (ProjectId id : gone_projects) {
            Value v = Value::object();
            v.set("project", project_json(old, id));
            Value tabs = Value::array();
            for (const auto& [tid, t] : old.tabs)
                if (t.project == id) tabs.push(tab_json(old, tid, true));
            v.set("tabs", std::move(tabs));
            emit("project_removed", std::move(v));
        }
        // The closed tabs and removed projects above still named the panes' agents.
        for (PaneId id : gone_panes) agents_.erase(id);
        cache_ = std::move(now);
    }
    // What windows show.
    std::set<std::pair<int, WindowId>> seen;
    for (const WinEvent& w : windows) {
        const WindowState* st = ws_.window(w.window);
        if (st && st->quick) continue;
        auto once = [&](int k) { return seen.insert({k, w.window}).second; };
        Value v = Value::object();
        v.set("window", str(w.window.to_string()));
        if (w.kind == ChangeKind::WindowClosed) {
            if (once(0)) emit("window_closed", std::move(v));
            continue;
        }
        if (!st) continue;
        if (w.kind == ChangeKind::WindowOpened) {
            if (!once(1)) continue;
            v.set("project", project_json(cache_, st->shown));
            emit("window_opened", std::move(v));
            continue;
        }
        if ((w.fields & field::kShown) && once(2)) {
            Value e = v;
            e.set("project", project_json(cache_, st->shown));
            emit("project_opened", std::move(e));
        }
        if ((w.fields & field::kActiveTab) && once(3)) {
            const Tab* t = ws_.shown_tab(w.window);
            if (!t) continue;
            v.set("project", project_json(cache_, st->shown));
            v.set("tab", tab_json(cache_, t->id, false));
            emit("tab_opened", std::move(v));
        }
    }
}

}  // namespace kt::ws
