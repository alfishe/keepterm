// The audit journal: an append-only JSON Lines record of what happened to the workspace, enough to
// read back later which projects and tabs were created, opened and closed, which agent sessions
// ran where, and to bring a closed tab or an agent session back by hand. Core code.
//
// One event per line, a compact JSON object with sorted keys:
//
//   {"event":"tab_closed","pid":4242,"seq":17,"time":"2026-12-03T10:15:02.310Z","v":1,
//    "project":{"id":"…","name":"api","path":"/src/api"},
//    "tab":{"id":"…","title":"server","panes":[{"id":"…","cwd":"/src/api","session":"…",
//           "agent":{"agent":"claude","session_id":"…","directory":"/src/api","command":"claude --model opus"}}]}}
//
// Events (each line carries everything needed to understand it on its own; there are no
// snapshots, a reader never needs an earlier line):
//   keepterm_started, keepterm_quit           {version, build}; a start with no quit before it
//                                             means the previous run ended abnormally
//   project_added, project_removed            {project}; removed also lists its tabs with panes
//   project_changed                           {project, before:{name, path}}
//   project_opened                            {window, project}: a window shows it now
//   tab_added, tab_closed                     {project, tab with panes}
//   tab_renamed                               {project, tab, before}
//   tab_moved                                 {tab, from, to}: to another project
//   tab_opened                                {window, project, tab}: a window selects it now
//   pane_added, pane_closed                   {project, tab, pane}; closed has exited (the shell
//                                             ended by itself) or detached (the session runs on
//                                             outside the workspace)
//   window_opened, window_closed              {window, project}
//   agent_started                             {project, tab, pane, agent:{agent, command, directory}}
//   agent_session                             {project, tab, pane, agent:{agent, session_id, directory, …}}:
//                                             the agent's own session id became known or changed;
//                                             `cd <directory> && <agent> --resume <session_id>`
//   agent_ended                               {project, tab, pane, agent, reason: exited |
//                                             pane_closed | tab_closed | project_removed}
//   audit_lost                                {lines}: the file could not be written for a while
//                                             and this many lines were dropped (written by the sink)
//
// A pane object is {id, cwd, session, shell?, private?, agent?}; agent is the last agent seen in
// the pane (from the monitor, else the pane's stored resume record). A project object is
// {id, name, path, shell?, kind?} with kind "scratch" or "quick" for the two fixed workspaces.
//
// Threads: the UI thread (the workspace's change bus, observe_agent, started, quitting).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agents/agent_resume.h"
#include "workspace/json.h"
#include "workspace/state.h"
#include "workspace/workspace.h"

namespace kt::ws {

inline constexpr int kAuditVersion = 1;

// Where complete lines go (each ends with '\n'). Never throws; a sink that cannot write keeps or
// drops lines on its own.
class IAuditSink {
public:
    virtual ~IAuditSink() = default;
    virtual void append(std::string line) = 0;
};

// What the GUI's monitor saw in a pane's session (PROCESS_INFO).
struct AgentObservation {
    std::string running;        // agent id of the foreground program; empty = none runs
    std::string command;        // the foreground command line
    std::string cwd;            // the pane's folder
    std::string saved_agent;    // the record the host would resume: agent id, session id, folder
    std::string saved_session;
    std::string saved_dir;
};

struct AuditOptions {
    std::uint32_t pid = 0;
    WriterInfo writer;
};

class AuditRecorder {
public:
    // Subscribes to `ws` (already loaded: its current content is the baseline, not an event).
    AuditRecorder(Workspace& ws, IAuditSink& sink, IClock& clock, AuditOptions opts = {});
    ~AuditRecorder();
    AuditRecorder(const AuditRecorder&) = delete;
    AuditRecorder& operator=(const AuditRecorder&) = delete;

    void started();
    // A window could not be set up (window, fonts, renderer): `error` says why. A start from
    // Explorer has no console for stderr; the journal keeps the reason.
    void start_failed(const std::string& error);
    void quitting();   // once; later calls do nothing
    void observe_agent(PaneId pane, const AgentObservation& o);

private:
    struct AgentSeen {
        std::string agent;
        std::string session_id;
        std::string directory;
        std::string command;
        bool running = false;
    };
    struct PaneDesc {
        ProjectId project;
        TabId tab;
        std::string cwd;
        std::string session;
        std::optional<ShellSpec> shell;
        bool is_private = false;
        std::optional<agents::AgentResume> stored;   // Pane::agent_resume
    };
    struct TabDesc {
        ProjectId project;
        std::optional<std::string> title;
        std::vector<PaneId> panes;
    };
    struct ProjectDesc {
        std::string name, path;
        std::optional<ShellSpec> shell;
    };
    struct Cache {
        std::map<ProjectId, ProjectDesc> projects;
        std::map<TabId, TabDesc> tabs;
        std::map<PaneId, PaneDesc> panes;
    };

    Cache build() const;
    void on_changes(std::span<const Change> changes);
    void emit(std::string_view event, json::Value fields);
    json::Value project_json(const Cache& c, ProjectId id) const;
    json::Value tab_json(const Cache& c, TabId id, bool with_panes) const;
    json::Value pane_json(const Cache& c, PaneId id) const;
    json::Value agent_json(PaneId id, const PaneDesc* d) const;
    json::Value where(const Cache& c, PaneId id) const;   // {project, tab, pane}
    // agent_ended when one runs; `forget` drops the pane's agent state.
    void agent_gone(const Cache& c, PaneId id, std::string_view reason, bool forget);

    Workspace& ws_;
    IAuditSink& sink_;
    IClock& clock_;
    AuditOptions opts_;
    Cache cache_;
    std::map<PaneId, AgentSeen> agents_;
    std::uint64_t seq_ = 0;
    bool quit_ = false;
    Subscription sub_;
};

// The intact events of a journal file, in file order. Torn lines (a crash in the middle of a
// write), blank lines and lines that are not a JSON object with "event" are counted and skipped.
struct AuditRead {
    std::vector<json::Value> events;
    std::size_t skipped = 0;
};
AuditRead parse_audit(std::string_view text);

// "audit-YYYY-MM.jsonl" for the UTC month of `unix_ms`: one file per month, never rewritten.
std::string audit_file_name(std::int64_t unix_ms);
// "2026-12-03T10:15:02.310Z"
std::string iso8601_ms(std::int64_t unix_ms);

}  // namespace kt::ws
