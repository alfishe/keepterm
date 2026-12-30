// The session host.
//
// Threads (blocking threads rather than one event loop per host):
//   main       setup, then the PTY reader: feed the terminal, append to the journal, fan out
//   pty-write  input and terminal replies to the PTY, in order
//   accept     one per endpoint; one reader and one writer thread per client
//   ticker     journal pump and flush, checkpoints, record.json, cwd queries
//   agents     agent capture into record.json and the agent restore (session/agent_keeper.h)
//   history    the warm store writer (session/history_writer.h), normal priority, fed from the
//              journal; it takes mu_ only for short bounded reads of the scrollback
//   janitor    store retention and repacking while this host holds the leader lock
//   shutdown   SIGTERM/SIGHUP (POSIX) or the end-session window (Windows): save and end
// One mutex (mu_) guards the terminal, the client list, the journal order and the record.
// Lock order: mu_, then a client's queue lock, then the PTY lock.

#include "session/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "base/fault.h"
#include "base/log.h"
#include "config/service.h"
#include "platform/paths.h"
#include "pty/pty.h"
#include "pty/shell_integration.h"
#include "resources/containment_setup.h"
#include "session/agent_context.h"
#include "session/agent_keeper.h"
#include "session/archive.h"
#include "session/client.h"
#include "session/cwd.h"
#include "session/history.h"
#include "session/history_catchup.h"
#include "session/history_index.h"
#include "session/history_writer.h"
#include "session/ipc.h"
#include "session/journal.h"
#include "session/os.h"
#include "session/pane_config.h"
#include "session/proc_chain.h"
#include "session/protocol.h"
#include "session/registry.h"
#include "store/file_io.h"
#include "store/retention.h"
#include "store/usage.h"
#include "vt/terminal.h"

#ifdef _WIN32
#include "pty/backends_win.h"
#endif

#ifndef KT_VERSION
#define KT_VERSION "0.0.0"
#endif

namespace kt::session {
namespace {

std::function<uint64_t(uint32_t)>& tree_memory_probe() {
    static std::function<uint64_t(uint32_t)> probe;
    return probe;
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#if defined(KT_FAULTS) && defined(_WIN32) && defined(_MSC_VER)
// host.exit.detach (fail): the exe's process-detach code hangs, as one does on a lock a killed
// thread held. A host must end without running it (os::exit_now).
std::atomic<bool> g_hang_at_detach{false};
void hang_at_detach_if_asked() {
    if (KT_FAULT_POINT("host.exit.detach")) g_hang_at_detach.store(true);
}
#else
void hang_at_detach_if_asked() {}
#endif

constexpr std::size_t kMaxClientQueue = 1u << 20;   // lagging client: RESYNC
constexpr std::size_t kMaxInputQueue = 1u << 20;    // PTY input backpressure
constexpr std::size_t kJournalChunk = 32u << 10;

uint64_t unix_now_s() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

struct Options {
    SessionId id;
    int64_t ready = -1;
    std::optional<SessionId> restore_from;
    // --restore-history <history_id>: continue a closed series from its final screen (Restore);
    // --resume-run <n>: then resume its n-th agent run (0 = the first).
    std::string restore_history;
    std::optional<std::size_t> resume_run;
    // --shown: a window shows the pane at the restore, so its agent resumes whatever its idle
    // time (agents.restore_awake_within).
    bool shown = false;
    std::string cwd;
    vt::GridSize size{80, 24};
    bool history = true;
    // The warm history store writer; --no-store turns it off. It writes only with
    // `history` on: private panes and session.history = false never write it.
    bool store = true;
    bool journal_fallback = false;
    pty::BackendChoice backend = pty::BackendChoice::Auto;
    pty::ExtendedOptions ext;  // extended.* of the config (Windows)
    uint32_t scrollback = 10'000;
    uint32_t ring = journal::kDefaultRing;
    uint64_t checkpoint_bytes = 4u << 20;
    std::chrono::milliseconds checkpoint_interval = 5min;
    std::chrono::milliseconds linger = 3000ms;
    std::vector<std::string> argv;
    // --env NAME=VALUE: the pane's variables for the shell (KEEPTERM_PANE, KEEPTERM_CONTROL,
    // KEEPTERM_PROFILE). They win over terminal.env of the config.
    std::vector<std::pair<std::string, std::string>> env;
    // Config (session/pane_config.h): the same files and --set values as the starting window.
    std::optional<std::string> config_file;
    std::vector<std::string> sets;
    PaneSettings pane;
    AgentSettings agents;
    // --private: a private pane; agent context telemetry withholds its values (also SET_OPTION
    // pane.private).
    bool private_pane = false;
    bool subreaper = false;   // host_process_setup() made this host a subreaper (Linux)
};

std::string backend_name(pty::BackendKind k) {
    switch (k) {
        case pty::BackendKind::Posix: return "posix";
        case pty::BackendKind::ConPty: return "conpty";
        case pty::BackendKind::ConsoleAgent: return "agent";
        case pty::BackendKind::OpenConsole: return "openconsole";
    }
    return "?";
}

std::string color_hex(uint32_t c) {
    char b[16];
    std::snprintf(b, sizeof b, "#%06x", c & 0xFFFFFFu);
    return b;
}

std::optional<uint32_t> parse_color(const std::string& s) {
    std::string t = s;
    if (!t.empty() && t[0] == '#') t.erase(0, 1);
    if (t.size() != 6) return std::nullopt;
    char* end = nullptr;
    const unsigned long v = std::strtoul(t.c_str(), &end, 16);
    if (!end || *end) return std::nullopt;
    return static_cast<uint32_t>(v);
}

pty::SpawnSpec shell_spec(const Options& o) {
    pty::SpawnSpec s;
    if (!o.argv.empty()) {
        s.argv = o.argv;
    } else {
#ifdef _WIN32
        std::string shell = os::getenv_utf8("COMSPEC");
        if (shell.empty()) shell = "cmd.exe";
        s.argv.push_back(shell);
#else
        std::string shell = os::getenv_utf8("SHELL");
        if (shell.empty()) shell = "/bin/sh";
        s.argv.push_back(shell);
        s.login_shell = true;
#endif
    }
#ifndef _WIN32
    s.env_edits.push_back({"TERM", std::string("xterm-256color")});
    s.env_edits.push_back({"COLORTERM", std::string("truecolor")});
#ifdef __APPLE__
    if (os::getenv_utf8("LANG").empty() && os::getenv_utf8("LC_ALL").empty() && os::getenv_utf8("LC_CTYPE").empty())
        s.env_edits.push_back({"LC_CTYPE", std::string("UTF-8")});
#endif
#endif
    s.env_edits.push_back({"TERM_PROGRAM", std::string("keepterm")});
    s.env_edits.push_back({"TERM_PROGRAM_VERSION", std::string(KT_VERSION)});
    s.env_edits.push_back({"KEEPTERM_SESSION", o.id.str()});
    // The GUI's own variables must not leak into the shell.
    s.env_edits.push_back({"KEEPTERM_HOST_LOG", std::nullopt});
    s.size = pty::GridSize{o.size.cols, o.size.rows, 0, 0};
    s.containment.session_id = o.id.str();
    apply_shell(o.pane, s, !o.argv.empty());
    for (const auto& [name, value] : o.env) {
        std::erase_if(s.env_edits, [&](const pty::EnvEdit& x) { return x.name == name; });
        s.env_edits.push_back({name, value});
    }
    return s;
}

struct Client {
    uint32_t id = 0;
    std::unique_ptr<Conn> conn;
    proto::Role role = proto::Role::Cli;
    bool attached = false;
    bool live = false;     // the snapshot is queued; output may follow
    proto::Resize size;
    bool exit_acked = false;

    std::mutex qmu;
    std::condition_variable qcv;
    std::deque<std::vector<std::byte>> q;
    std::size_t qbytes = 0;
    std::size_t sending = 0;   // under qmu: the frame the writer took from q and is sending
    bool closed = false;
};

class Host final : public vt::TerminalSink {
public:
    explicit Host(Options o) : o_(std::move(o)) {}
    int run();

    // TerminalSink, called inside feed() under mu_.
    // While the old history replays (replaying_), the terminal's answers and events belong to a
    // shell that no longer exists: they are dropped; the title is taken from record.json.
    void reply(std::span<const std::byte> bytes) override {
        if (!replaying_) push_input(bytes, true);
    }
    void title_changed(std::u8string_view t) override;
    void cwd_changed(const vt::CwdReport& r) override;
    void bell() override;
    void command_started(std::u8string_view line) override;
    void command_finished(std::optional<int> exit_code) override;

private:
    Result<void> setup();
    void fail_ready(const std::string& why);
    void pty_reader();
    void pty_writer();
    void accept_loop(ipc::Listener* l);
    void client_reader(std::shared_ptr<Client> c);
    void client_writer(std::shared_ptr<Client> c);
    // Bytes queued for the clients or being sent to them (a slow client's resync snapshot).
    std::size_t client_bytes_pending();
    void ticker();
    // Pushes the session's programs out of memory (os::reclaim_memory) on a thread of its own,
    // after compressing the scrollback and trimming the host's heap; one at a time. Silent.
    void reclaim_session_memory(const char* why) noexcept;
    void integration_loop();
    void on_shutdown(bool final, bool end_tree);
    void make_keeper();
    void agents_loop();
    // An agent that is gone keeps its record for kAgentGoneGraceMs (see agent_gone_ms_), also
    // through the capture at quit.
    void capture_agent();
    // Puts the pane to sleep with `rec` as its agent (no process to end): the clients see it
    // asleep and the first key starts it. For a restore of a pane that slept, and for a restore
    // that did not get the agent going while the shell waits idle.
    // `title`: the pane's name while it sleeps (the agent's title when it last ran).
    void enter_sleep(const agents::AgentResume& rec, uint64_t since, uint64_t memory, const std::string& why,
                     const std::string& title, const std::string& wake_error = {});
    // agents.restore_awake_within: why the restored agent comes back asleep (no window shows the
    // pane and it was idle longer), empty when it resumes.
    std::string lazy_restore_reason();
    // Records the time of the pane's activity in record.json, at most every
    // min(60 s, restore_awake_within / 4).
    void note_activity(const AgentSettings& s);
    // agents.hibernate: ends the recorded agent when it waits idle at its prompt and runs no
    // shell; `why` for the log. False when it does not qualify now (the reason is logged once
    // per `quiet` spell).
    bool hibernate_agent(const char* why, bool& said);
    // The recorded agent says it waits at its prompt, so its output now is no activity.
    bool output_of_idle_agent();
    // Starts the sleeping agent again with its session, then gives it the input held meanwhile.
    void wake_agent();
    // Under mu_: ends the run of `before` and starts one for `after` in record_.agent_runs.
    void log_agent_run(const std::optional<agents::AgentResume>& before, const std::optional<agents::AgentResume>& after,
                       uint64_t now);
    // PROCESS_INFO with the foreground chain (read outside mu_).
    proto::ProcessInfo process_info_full();
    Result<pty::Pid> foreground();

    // Under mu_.
    void enqueue(Client& c, std::vector<std::byte> frame);
    void broadcast(const std::vector<std::byte>& frame);
    void send_snapshot(Client& c, bool resync);
    void apply_resize(const proto::Resize& s);
    void set_leader(const std::shared_ptr<Client>& c);
    void cwd_report(CwdSource src, const std::string& path);
    int gui_clients_locked() const;
    // `fg`: the PTY's foreground_pid(), asked for without mu_ (process_info_full).
    proto::ProcessInfo process_info_locked(const Result<pty::Pid>& fg);
    void journal_append(journal::Kind k, uint64_t seq, std::span<const std::byte> b);
    void mark_record_dirty() { record_dirty_ = true; }

    void push_input(std::span<const std::byte> bytes, bool from_terminal);
    Result<void> write_checkpoint();
    void write_record_now();
    void finish(bool delete_folder);
    void start_store(const std::string& shell);
    // Takes the series writer lock of `history_id` (once; waits up to 5 s).
    Result<void> lock_series(const std::string& history_id);
    void stop_store(std::optional<uint64_t> ended_ms);

    Options o_;
    os::Paths paths_;
    std::unique_ptr<Registry> reg_;
    std::string state_dir_;
    uint64_t start_time_ = 0;

    std::mutex mu_;
    std::unique_ptr<vt::Terminal> term_;
    std::unique_ptr<journal::Writer> journal_;
    std::unique_ptr<HistoryWriter> store_;            // set in setup(), stopped before exit
    std::unique_ptr<store::JanitorThread> janitor_;
    std::vector<std::shared_ptr<Client>> clients_;
    std::weak_ptr<Client> leader_;
    uint32_t next_client_id_ = 1;
    uint32_t next_snapshot_id_ = 1;
    CwdTracker cwd_;
    RecoveryRecord record_;
    std::string backend_note_;   // ProcessInfo::backend_note; set once at the spawn
    std::string oc_skipped_;     // Windows: the reason in the marker of an earlier OpenConsole failure
    bool record_dirty_ = false;
    uint64_t output_since_checkpoint_ = 0;
    uint64_t output_total_ = 0;   // under mu_: all output, for the quiet-time memory release
    Clock::time_point last_checkpoint_ = Clock::now();
    uint64_t last_checkpoint_seq_ = UINT64_MAX;
    std::atomic<bool> ended_{false};   // EXIT_STATUS sent
    bool delete_on_end_ = false;  // KILL from a client: the pane is gone
    bool pane_closed_ = false;    // EXIT_ACK{pane_closed}
    bool gui_seen_ = false;       // under mu_: a GUI client attached once
    std::atomic<bool> replaying_{false};   // recover_session() feeds the old history
    HistoryCatchUp* catchup_ = nullptr;    // while replaying_ with the store: gets the commands
    std::unique_ptr<store::LockFile> host_lock_, series_lock_;
    std::condition_variable exit_cv_;

    std::mutex pty_mu_;
    std::unique_ptr<pty::IPty> pty_;

    std::mutex in_mu_;
    std::condition_variable in_cv_;
    std::deque<std::vector<std::byte>> in_q_;
    std::size_t in_bytes_ = 0;
    bool in_stop_ = false;

    std::unique_ptr<ipc::Listener> listener_, int_listener_;
    std::atomic<bool> stopping_{false};
    // Answers being made: a kill ends the shell before its reply is queued, so finish() waits for
    // these as well as for the queues, or the host exits before the client hears back.
    std::atomic<int> replies_due_{0};

    // Agents: the keeper, the pending restore, the live agents.* keys.
    std::unique_ptr<AgentKeeper> keeper_;
    // Agent context telemetry (session/agent_context.h); ticked by agents_loop.
    std::unique_ptr<AgentContextKeeper> context_;
    std::optional<AgentSettings> context_settings_;   // under agents_mu_: new agents.* keys
    void wake_agents() {
        std::lock_guard lk(agents_mu_);
        agents_wake_ = true;
        agents_cv_.notify_all();
    }
    std::optional<agents::AgentResume> restore_agent_;   // set in setup(), taken by agents_loop
    std::string agent_forgotten_;              // under mu_: the session "Forget agent session" dropped
    // Under mu_: when a capture first found the recorded agent gone (Unix ms, 0 = it runs). The
    // record goes only after kAgentGoneGrace: an agent killed by a shutdown goes a moment before
    // its host, which must not take that for the user ending it.
    uint64_t agent_gone_ms_ = 0;
    static constexpr uint64_t kAgentGoneGraceMs = 15'000;
    std::atomic<bool> resume_now_{false};      // SET_OPTION agent.resume_now, taken by agents_loop
    // agents.hibernate. asleep_ (under mu_) is the agent the host ended for being idle; while
    // sleeping_ the clients' input is held in held_ (under hold_mu_), and the first of it wakes
    // the agent: after its resume the held input goes to it. SET_OPTION agent.hibernate_now ends
    // a qualifying agent at once (tests, the command palette).
    std::optional<agents::AgentResume> asleep_;
    // Under mu_: the agent of asleep_ is gone and the hibernation counted and logged. Clients see
    // it asleep only from then on, not while it is still being ended.
    bool asleep_shown_ = false;
    uint64_t asleep_since_ = 0;    // under mu_: Unix seconds the agent was ended
    uint64_t asleep_memory_ = 0;   // under mu_: what its process tree held then (bytes, 0 = unknown)
    std::string wake_error_;       // under mu_: why the last wake did not start it (it sleeps on)
    // Under mu_: the pane's title as programs last set it (OSC 0/2), and the one it had while the
    // sleeping agent ran: the agent clears its title when it ends, and the pane keeps its name.
    std::string last_title_;
    // The title the restored record had: the agent's while it ran. The restored shell may set its
    // own at once (cmd.exe does), so a pane restored asleep takes this one.
    std::string restored_title_;
    std::string asleep_title_;
    std::atomic<bool> sleeping_{false};
    // Input is never held for long: from a wake until the agent is ready (then the held keys go
    // to it), kWakeAskGrace after its process runs when it is not ready by then, kWakeHoldMax at
    // most (then the held keys are dropped and the keys go to the terminal again). SET_OPTION agent.release_input ends the
    // hold and the wait for the agent at once (a stuck wake, from the CLI or MCP).
    static constexpr std::chrono::seconds kWakeHoldMax{10};
    static constexpr std::chrono::seconds kWakeAskGrace{3};
    std::atomic<bool> wake_cancel_{false};
    std::size_t release_held(bool deliver, std::string_view why);
    std::atomic<bool> wake_now_{false};
    std::atomic<bool> hibernate_now_{false};
    std::atomic<uint32_t> hibernations_{0};
    // The process that runs this pane's agent conversation and started it first (0: none); the
    // agents thread looks with each foreground chain check.
    std::atomic<uint32_t> agent_twin_{0};
    void check_agent_twin(const proto::ProcessInfo& pi);
    std::mutex hold_mu_;
    std::string held_;
    static constexpr std::size_t kMaxHeld = 64u << 10;
    std::atomic<uint64_t> last_input_ns_{0};
    // session.reclaim_after (live): how long without input or output until the session's
    // programs are pushed out of memory; 0 = never. SET_OPTION memory.reclaim_now asks at once.
    std::atomic<int64_t> reclaim_after_ms_{15 * 60 * 1000};
    std::atomic<bool> reclaim_now_{false};
    std::shared_ptr<std::atomic<bool>> reclaiming_ = std::make_shared<std::atomic<bool>>(false);
    std::atomic<uint32_t> reclaims_{0};   // started, for PROCESS_INFO
    std::atomic<uint32_t> heap_trims_{0};   // quiet-time release_free_memory calls, for PROCESS_INFO
    std::atomic<bool> last_reclaim_asked_{false};
    std::unique_ptr<config::ConfigService> cfg_svc_;
    std::vector<config::Subscription> cfg_subs_;
    std::mutex agents_mu_;
    std::condition_variable agents_cv_;
    bool agents_wake_ = false;   // under agents_mu_: settings changed or shutdown
    std::atomic<int> client_threads_{0};
    std::mutex save_mu_;   // checkpoints and record writes
};

// ------------------------------------------------------------------------------- setup

void Host::fail_ready(const std::string& why) {
    log::error("host", why);
    os::signal_ready(o_.ready, "ERR " + why);
    o_.ready = -1;
}

Result<void> Host::setup() {
    auto p = os::paths();
    if (!p) return Unexpected(p.error());
    paths_ = *p;
    reg_ = std::make_unique<Registry>(paths_);
    state_dir_ = os::join(paths_.state_sessions, o_.id.str());
    start_time_ = os::process_start_time(os::current_pid());

    vt::TerminalOptions topts;
    topts.scrollback_lines = o_.scrollback;
    topts.scrollback_max_bytes = o_.pane.scrollback_bytes;

    record_.id = o_.id;
    record_.created_unix_ms = os::unix_ms();
    record_.history = o_.history;
    record_.store = o_.history && o_.store;
    record_.restored_from = o_.restore_from;
    std::string start_cwd = o_.cwd;
    std::string separator;

    // The session folder and its host lock, held while this process lives.
    if (auto r = os::make_private_dir(state_dir_); !r) return r;
    if (auto l = wait_lock(platform::paths::from_utf8(os::join(state_dir_, kHostLockFile)), 5s)) {
        host_lock_ = std::move(*l);
    } else {
        log::warn("host", "host lock: " + l.error().what);
    }

    // the old history before the child starts and before any client.
    std::string old_dir;
    std::unique_ptr<store::LockFile> old_lock;
    if (o_.restore_from) {
        old_dir = os::join(paths_.state_sessions, o_.restore_from->str());
        if (!has_session_files(old_dir)) {
            // A restore of it ran before and removed it, but its pane never learned the new id:
            // continue from the newest dead successor.
            if (auto succ = find_successor(paths_.state_sessions, *o_.restore_from)) {
                log::info("host", "restore source " + o_.restore_from->str() + " is gone; continuing from " + *succ);
                old_dir = *succ;
                const std::string name = std::filesystem::path(platform::paths::from_utf8(*succ)).filename().string();
                if (auto sid = SessionId::parse(name)) record_.restored_from = *sid;
            }
        }
        // No host runs there and no archiver reads it while we do.
        auto ol = wait_lock(platform::paths::from_utf8(os::join(old_dir, kHostLockFile)), 5s);
        if (!ol) return Unexpected(ol.error());
        old_lock = std::move(*ol);
        if (o_.history) {
            std::unique_ptr<HistoryCatchUp> catchup;
            std::unique_ptr<store::Catalog> cat;
            std::unique_ptr<store::SessionStore> st;
            if (o_.store) {
                // The store catches up from the old journal while the replay runs.
                auto old_rec = read_recovery_record(old_dir);
                const std::string hid = old_rec && !old_rec->history_id.empty() ? old_rec->history_id
                                                                                 : o_.restore_from->str();
                if (auto r = lock_series(hid); !r) return r;
                const auto root = platform::paths::from_utf8(os::join(paths_.state, "history"));
                auto c = store::Catalog::open(root / store::kCatalogFile);
                if (!c) return Unexpected(c.error());
                cat = std::move(*c);
                store::SessionRow row;
                row.id = hid;
                row.cwd = old_rec ? old_rec->cwd : std::string();
                row.shell = old_rec ? old_rec->shell : std::string();
                row.started_ms = old_rec ? old_rec->created_unix_ms : os::unix_ms();
                auto so = store::SessionStore::open(root, *cat, row);
                if (!so) return Unexpected(so.error());
                st = std::move(*so);
                CatchUpOptions co;
                co.term = topts;
                co.cwd = row.cwd;
                catchup = std::make_unique<HistoryCatchUp>(*st, *cat, co);
            }
            replaying_ = true;
            catchup_ = catchup.get();
            auto rec = catchup ? catchup->run(old_dir, this) : recover_session(old_dir, topts, this);
            catchup_ = nullptr;
            replaying_ = false;
            if (!rec) return Unexpected(rec.error());
            (void)KT_FAULT_POINT("host.restore.caught_up");
            if (catchup) {
                const auto& cs = catchup->stats();
                log::info("history", "caught up from " + old_dir + ": " + std::to_string(cs.raw_bytes) + " raw bytes, " +
                                         std::to_string(cs.lines) + " lines (" + std::to_string(cs.lines_skipped) +
                                         " stored before), " + std::to_string(cs.commands) + " commands" +
                                         (cs.raw_gap ? ", raw gap " + std::to_string(cs.raw_gap) : std::string()) +
                                         (cs.text_misaligned ? ", text misaligned" : ""));
            }
            log::info("host", "recovered " + o_.restore_from->str() + ": checkpoint " +
                                  (rec->checkpoint_seq ? std::to_string(*rec->checkpoint_seq) : std::string("none")) +
                                  ", " + std::to_string(rec->replayed_records) + " records, " +
                                  std::to_string(rec->replayed_bytes) + " bytes" + (rec->ring_only ? ", ring only" : "") +
                                  (rec->note.empty() ? "" : "; " + rec->note));
            term_ = std::move(rec->term);
            if (rec->record) {
                record_.history_id = rec->record->history_id.empty() ? o_.restore_from->str() : rec->record->history_id;
                if (start_cwd.empty()) start_cwd = rec->record->cwd;
                record_.title = rec->record->title;
                last_title_ = rec->record->title;
                restored_title_ = rec->record->title;
                record_.tab_title = rec->record->tab_title;
                record_.agent = rec->record->agent;
                record_.agent_restore = rec->record->agent_restore;
                record_.asleep_since = rec->record->asleep_since;
                record_.asleep_memory = rec->record->asleep_memory;
                record_.asleep_title = rec->record->asleep_title;
                record_.active_unix = rec->record->active_unix;
                record_.theme_fg = rec->record->theme_fg;
                record_.theme_bg = rec->record->theme_bg;
                record_.theme_cursor = rec->record->theme_cursor;
                record_.agent_runs = rec->record->agent_runs;
                record_.restores = rec->record->restores;
                if (record_.project.is_null()) record_.project = rec->record->project;
            }
            record_.restores.push_back(record_.created_unix_ms);
            separator = restored_separator(rec->last_unix_ms ? rec->last_unix_ms : os::unix_ms());
        } else if (auto r = read_recovery_record(old_dir)) {
            record_.history_id = r->history_id.empty() ? o_.restore_from->str() : r->history_id;
            if (start_cwd.empty()) start_cwd = r->cwd;
            record_.agent = r->agent;
            record_.agent_restore = r->agent_restore;
            record_.asleep_since = r->asleep_since;
            record_.asleep_memory = r->asleep_memory;
            record_.active_unix = r->active_unix;
            record_.agent_runs = r->agent_runs;
            record_.restores = r->restores;
            record_.restores.push_back(record_.created_unix_ms);
            if (record_.project.is_null()) record_.project = r->project;
        }
    }
    // A closed series: its final screen, and the series goes on under its id.
    if (!o_.restore_history.empty() && !o_.restore_from) {
        const std::string hid = o_.restore_history;
        // One writer per series: a running host of it makes this restore fail.
        if (o_.history && o_.store) {
            if (auto r = lock_series(hid); !r) return r;
        }
        auto man = read_manifest(paths_.state, hid);
        if (!man) return Unexpected(man.error());
        const HistoryEntry e = entry_from_manifest(*man);
        const std::string snap_path = os::join(os::join(os::join(paths_.state, "history"), hid), kFinalSnapshotFile);
        if (auto snap = os::read_file(snap_path, 1u << 30)) {
            auto t = vt::Terminal::restore(std::as_bytes(std::span(snap->data(), snap->size())), topts, this);
            if (t) term_ = std::move(*t);
            else log::warn("host", "final screen of " + hid + ": " + t.error().what);
        }
        if (o_.history) record_.history_id = hid;
        record_.title = e.title;
        record_.tab_title = e.tab_title;
        record_.project = e.project;
        record_.agent_runs = e.agents;
        record_.restores = e.restores;
        record_.restores.push_back(record_.created_unix_ms);
        if (start_cwd.empty()) start_cwd = expand_tilde(e.cwd_last, os::home_dir());
        if (term_) separator = restored_separator(e.ended_ms ? *e.ended_ms : e.last_used_ms ? e.last_used_ms : os::unix_ms());
        log::info("host", "restoring closed session " + hid + (term_ ? " from its final screen" : " without a screen"));
    }
    // with agents.restore off the record goes; otherwise the old pane's agent is
    // resumed once the new shell is idle.
    if (!o_.agents.restore) {
        record_.agent = json::Value::null();
        record_.asleep_since = record_.asleep_memory = 0;
    } else if (o_.restore_from && record_.agent_restore) {
        restore_agent_ = agent_record_from_json(record_.agent);
    }
    // An agent run of the series chosen to resume (Session History, `history restore`).
    if (o_.resume_run) {
        const std::vector<AgentRun> runs = record_.agent_runs;
        if (*o_.resume_run < runs.size()) {
            const AgentRun& run = runs[*o_.resume_run];
            restore_agent_ = agents::AgentResume{run.agent, run.conversation, expand_tilde(run.cwd, os::home_dir()), run.args};
        } else {
            log::warn("host", "--resume-run " + std::to_string(*o_.resume_run) + ": the session has " +
                                  std::to_string(runs.size()) + " agent runs");
        }
    }
    if (!term_) {
        auto t = vt::Terminal::create(o_.size, topts, this);
        if (!t) return Unexpected(t.error());
        term_ = std::move(*t);
    } else {
        term_->set_scrollback_limit(o_.scrollback);
        term_->set_scrollback_max_bytes(o_.pane.scrollback_bytes);
        // The resize to the pane's size waits for the journal: rows it pushes off the screen go
        // through the store like any output (below).
    }
    vt::ThemeColors theme;
    if (auto c = parse_color(record_.theme_fg)) theme.fg = *c;
    if (auto c = parse_color(record_.theme_bg)) theme.bg = *c;
    if (auto c = parse_color(record_.theme_cursor)) theme.cursor = *c;
    term_->set_theme(theme);

    if (start_cwd.empty()) start_cwd = os::home_dir();
    start_cwd = nearest_existing_dir(start_cwd);
    cwd_.set_initial(start_cwd);
    record_.cwd = cwd_.cwd();
    record_.cwd_source = std::string(to_string(cwd_.source()));

    // History folder and journal.
    if (o_.history) {
        std::string why;
        auto store = os::open_journal_store(os::join(state_dir_, kJournalFile), journal::kRingOffset + o_.ring,
                                            o_.journal_fallback, &why);
        if (!store) return Unexpected(store.error());
        const bool mapped = (*store)->mapped();
        uint32_t flags = mapped ? 0u : journal::kFlagFallback;
        if (o_.restore_from || !o_.restore_history.empty()) flags |= journal::kFlagRestored;
        journal_ = std::make_unique<journal::Writer>(std::move(*store), o_.id, o_.ring, flags);
        journal_->set_size(term_->size().cols, term_->size().rows);
        if (!mapped) log::info("host", "journal: buffered fallback (" + why + ")");
        if (record_.history_id.empty()) record_.history_id = o_.id.str();
    }
    // A restore commits before the series goes on: its first checkpoint (the
    // restored screen) and its record, then the old folder goes. A restore that dies before
    // that has added nothing to the store but the old folder's catch-up; after it, the new
    // folder has all the old one had, and find_successor() leads a later restore to it.
    if (o_.history && (o_.restore_from || !o_.restore_history.empty())) {
        if (auto r = write_checkpoint(); !r) log::warn("host", "restored checkpoint: " + r.error().what);
        write_record_now();
    }
    (void)KT_FAULT_POINT("host.restore.checkpointed");
    if (!old_dir.empty() && old_dir != state_dir_) {
        old_lock.reset();  // Windows removes no folder with an open file
        (void)os::remove_tree(old_dir);
    }
    if (o_.history && o_.store) {
        const pty::SpawnSpec probe = shell_spec(o_);
        start_store(probe.argv.empty() ? std::string() : probe.argv[0]);
    }
    if (term_->size().cols != o_.size.cols || term_->size().rows != o_.size.rows) {
        const uint64_t seq = term_->stream_offset();
        term_->resize(o_.size);
        const std::byte payload[4] = {std::byte(o_.size.cols & 0xFF), std::byte(o_.size.cols >> 8),
                                      std::byte(o_.size.rows & 0xFF), std::byte(o_.size.rows >> 8)};
        journal_append(journal::Kind::Resize, seq, payload);
        if (journal_) journal_->set_size(o_.size.cols, o_.size.rows);
    }
    if (!separator.empty()) {
        if (!term_->at_line_start()) separator = "\r\n" + separator;
        const uint64_t seq = term_->stream_offset();
        term_->feed(separator);
        journal_append(journal::Kind::Output, seq, std::as_bytes(std::span(separator.data(), separator.size())));
#ifdef _WIN32
        // ConPTY (and the agent behind it) repaints the whole screen when it starts (ESC[2J): the
        // restored lines and the separator go to the scrollback first, the shell gets a blank screen.
        const uint16_t used = term_->cursor().row;
        if (used > 0) {
            std::string scroll = "\x1b[" + std::to_string(term_->size().rows) + ";1H" + std::string(used, '\n') + "\x1b[H";
            const uint64_t seq2 = term_->stream_offset();
            term_->feed(scroll);
            journal_append(journal::Kind::Output, seq2, std::as_bytes(std::span(scroll.data(), scroll.size())));
        }
#endif
    }

    if (o_.history) {
        if (auto r = write_checkpoint(); !r) log::warn("host", "first checkpoint: " + r.error().what);
    }

    // The endpoint before the child: a client that sees the record can connect.
    auto l = ipc::listen(os::endpoint_name(paths_, o_.id));
    if (!l) return Unexpected(l.error());
    listener_ = std::move(*l);

#ifdef _WIN32
    // keepterm-conhost failed in an earlier host of this boot and this keepterm build: do not try
    // it again in every new session (each start that fails costs up to 10 s). A reboot or another
    // build tries again; an explicit --pty=openconsole always does.
    const std::string oc_marker = os::join(paths_.runtime, "openconsole-failed");
    std::string oc_key = std::string(KT_VERSION) + " " + os::hex(os::boot_id().bytes);
    {
        std::error_code ec;
        const auto t = std::filesystem::last_write_time(platform::paths::from_utf8(os::self_exe()), ec);
        if (!ec) oc_key += " " + std::to_string(t.time_since_epoch().count());
        oc_key += "\n";
    }
    if (o_.backend == pty::BackendChoice::Auto && o_.ext.openconsole) {
        if (auto f = os::read_file(oc_marker, 4096); f && f->starts_with(oc_key)) {
            o_.ext.openconsole = false;
            oc_skipped_ = f->substr(oc_key.size());
        }
    }
#endif
    // The child.
    pty::SpawnSpec spec = shell_spec(o_);
    spec.cwd = start_cwd;
    record_.shell = spec.argv.empty() ? std::string() : spec.argv[0];
    std::string int_endpoint;
    if (o_.argv.empty() && o_.pane.shell_integration && os::getenv_utf8("KEEPTERM_SHELL_INTEGRATION") != "0") {
        const pty::BackendKind kind = pty::resolve_backend(o_.backend, o_.ext);
        if (!pty::expected_caps(kind).osc_passthrough) {
            // The console agent loses OSC sequences: the side channel carries them.
            int_endpoint = os::endpoint_name(paths_, o_.id, true);
            if (auto il = ipc::listen(int_endpoint, 8)) {
                int_listener_ = std::move(*il);
            } else {
                int_endpoint.clear();
            }
        }
        bool console_vt = true;
#ifdef _WIN32
        // The agent's console is the system's: before Windows 10 1511 it shows the marks as text.
        console_vt = kind != pty::BackendKind::ConsoleAgent || pty::win::system_console_vt();
#endif
        if (auto dir = pty::install_integration_scripts(paths_.state)) {
            pty::apply_integration(spec, *dir, int_endpoint, console_vt);
        } else {
            log::warn("host", "shell integration: " + dir.error().what);
        }
    }
    // Containment of the child: a job on Windows (created by the PTY backend), a
    // delegated cgroup or the subreaper on Linux, tracking on macOS.
    resources::HostContainment contain = resources::setup_host_containment(o_.id.str(), os::profile(), o_.subreaper);
    if (!contain.note.empty()) log::info("host", "containment: " + contain.note);
    spec.containment.kind = contain.kind;
    spec.containment.cgroup_procs_fd = contain.procs_fd;
    spec.containment.handle = contain.handle;
    auto child = pty::spawn(spec, o_.backend, o_.ext);
    resources::release_host_containment(contain);
    if (!child) return Unexpected(child.error());
    pty_ = std::move(*child);
    record_.backend = backend_name(pty_->kind());
#ifdef _WIN32
    if (pty_->kind() != pty::BackendKind::OpenConsole) {
        if (std::string why = pty::openconsole_failure(); !why.empty()) {
            backend_note_ = "OpenConsole failed: " + why + "; using " + record_.backend;
            if (auto w = os::write_file_atomic(oc_marker, oc_key + why); !w) log::warn("host", "openconsole marker: " + w.error().what);
        } else if (!oc_skipped_.empty()) {
            backend_note_ = "OpenConsole failed in an earlier session: " + oc_skipped_ + "; using " + record_.backend;
        }
    }
#endif
    record_.cols = o_.size.cols;
    record_.rows = o_.size.rows;
    record_.updated_unix_ms = os::unix_ms();
    write_record_now();

    RegistryRecord rr;
    rr.id = o_.id;
    rr.host = {os::current_pid(), start_time_};
    rr.boot_id = os::hex(os::boot_id().bytes);
    rr.endpoint = os::endpoint_name(paths_, o_.id);
    rr.build_key = build_key();
    rr.version = KT_VERSION;
    rr.profile = os::profile();
    rr.created_unix_ms = record_.created_unix_ms;
    if (auto r = reg_->write(rr); !r) log::warn("host", "registry record: " + r.error().what);
    return {};
}

// ------------------------------------------------------------------------------- run

int Host::run() {
    os::watch_shutdown([this](bool final) { on_shutdown(final, false); });
    if (auto r = setup(); !r) {
        fail_ready(r.error().what);
        if (listener_) listener_->close();
        if (reg_) reg_->remove(o_.id);
        // A failed restore must not lose the old folder; our own folder is empty.
        if (!state_dir_.empty()) (void)os::remove_tree(state_dir_);
        return 1;
    }
    make_keeper();
    if (store_) {
        // One janitor across processes (the lock file); the others stay idle and retry.
        // The config is read at every pass: a host lives long, Settings changes the limits.
        store::JanitorThread::Options jo;
        const config::LoadOptions lo = load_options(o_.config_file, o_.sets);
        jo.policy = [lo] { return store::policy_from_config(config::Config::load(lo)); };
        jo.per_session = [lo, paths = paths_] { return history_policy_for(config::Config::load(lo), paths); };
        jo.on_report = [](const store::JanitorReport& r) {
            if (r.expired || r.closed_sessions || r.over_session_cap || r.over_total_cap || r.recompressed || r.trimmed) {
                log::info("history", "janitor: expired " + std::to_string(r.expired) + " (raw " +
                                         std::to_string(r.raw_expired) + "), capped " +
                                         std::to_string(r.over_session_cap + r.over_total_cap) + ", repacked " +
                                         std::to_string(r.recompressed) + ", trimmed " + std::to_string(r.trimmed));
            }
            if (r.pins_over_cap) log::warn("history", "pinned history alone exceeds storage.max_total");
        };
        janitor_ = std::make_unique<store::JanitorThread>(platform::paths::from_utf8(os::join(paths_.state, "history")), jo);
    }
    std::thread(&Host::pty_writer, this).detach();
    std::thread(&Host::accept_loop, this, listener_.get()).detach();
    if (int_listener_) std::thread(&Host::integration_loop, this).detach();
    std::thread(&Host::ticker, this).detach();
    std::thread(&Host::agents_loop, this).detach();
    if (!os::signal_ready(o_.ready, "OK " + std::to_string(os::current_pid()))) {
        // The spawner timed out and gave up on us: nobody will attach, so end like a KILL.
        log::warn("host", "session " + o_.id.str() + ": nobody waits for the ready line, ending");
        {
            std::lock_guard lk(mu_);
            delete_on_end_ = true;
        }
        std::lock_guard pl(pty_mu_);
        (void)pty_->signal(pty::PtySignal::Kill);
    }
    o_.ready = -1;
    log::info("host", "session " + o_.id.str() + " ready, backend " + record_.backend);
    pty_reader();
    return 0;
}

void Host::journal_append(journal::Kind k, uint64_t seq, std::span<const std::byte> b) {
    if (!journal_) return;
    const uint64_t now = os::unix_ms();
    if (k != journal::Kind::Output) {
        journal_->append(k, seq, b, now);
        return;
    }
    while (!b.empty()) {
        const std::size_t n = std::min(b.size(), kJournalChunk);
        journal_->append(k, seq, b.first(n), now);
        seq += n;
        b = b.subspan(n);
    }
}

void Host::pty_reader() {
    // One read is one journal record and one feed, so a replay of the journal feeds the
    // terminal in the same pieces and OSC 133 marks get the same seq.
    std::vector<std::byte> buf(kJournalChunk);
    for (;;) {
        auto r = pty_->read(buf);
        if (!r) {
            log::warn("host", "pty read: " + r.error().what);
            break;
        }
        if (r->bytes) {
            const auto bytes = std::span<const std::byte>(buf.data(), r->bytes);
            // Outside the terminal lock: the storage thread takes it for the text tap.
            if (store_) store_->wait_room(bytes.size());
            std::lock_guard lk(mu_);
            const uint64_t seq = term_->stream_offset();
            term_->feed(bytes);
            journal_append(journal::Kind::Output, seq, bytes);
            output_since_checkpoint_ += bytes.size();
            output_total_ += bytes.size();
            std::vector<std::byte> frame;
            proto::encode(proto::Output{seq, bytes}, frame);
            for (auto& c : clients_) {
                if (c->live) enqueue(*c, frame);
            }
        }
        if (r->eof || stopping_) break;
    }
    if (stopping_) {
        // on_shutdown() owns the end.
        for (;;) std::this_thread::sleep_for(1h);
    }
    std::optional<pty::ExitStatus> st = pty_->exit_status();
    for (int i = 0; !st && i < 300; ++i) {
        std::this_thread::sleep_for(10ms);
        st = pty_->exit_status();
    }
    proto::ExitStatus es;
    es.code = st ? st->code : -1;
    es.signal = st && st->signal ? *st->signal : 0;
    es.ended_unix_ms = os::unix_ms();
    bool pane_closed = false;
    {
        std::unique_lock lk(mu_);
        es.final_seq = term_->stream_offset();
        ended_ = true;
        record_.exit_code = es.code;
        std::vector<std::byte> frame;
        proto::encode(es, frame);
        bool any_gui = false;
        for (auto& c : clients_) {
            if (!c->attached) continue;
            enqueue(*c, frame);
            any_gui = any_gui || c->role == proto::Role::Gui;
        }
        // No GUI attached yet: the one that spawned this host may be on its way (the program
        // ended first). It gets the screen and EXIT_STATUS when it attaches; without the wait
        // the host would be gone and the pane would take it for a dead session to restore.
        // A KILL (or a spawner that gave up) ends the pane: nobody is waited for then.
        const bool awaited = !gui_seen_ && !delete_on_end_;
        if (any_gui || awaited) {
            exit_cv_.wait_for(lk, o_.linger, [&] {
                bool gui = false;
                for (auto& c : clients_) {
                    if (!c->attached || c->role != proto::Role::Gui) continue;
                    if (!c->exit_acked) return false;
                    gui = true;
                }
                return gui || !awaited;
            });
        }
        pane_closed = delete_on_end_ || pane_closed_;
    }
    log::info("host", "shell ended with " + std::to_string(es.code));
    finish(pane_closed);
}

void Host::finish(bool delete_folder) {
    stopping_ = true;
    if (listener_) listener_->close();
    if (int_listener_) int_listener_->close();
    reg_->remove(o_.id);
    // A closed pane with the store is archived: the archive catches the store up
    // from the journal, seals it and keeps the final screen; the series stays open until then.
    const bool archive = delete_folder && store_ != nullptr;
    if (archive) {
        // The store has all the output now: a checkpoint at its end leaves the archive only the
        // screen to store, however far the journal ring has wrapped since the last one.
        stop_store(std::nullopt);
        store_->release();
        (void)write_checkpoint();
        write_record_now();
    } else {
        stop_store(os::unix_ms());   // the shell ended: the session's history is complete
    }
    {
        std::lock_guard sl(save_mu_);
        if (journal_) (void)journal_->flush();
        if (archive) {
            ArchiveOptions ao;
            ao.state = paths_.state;
            ao.term.scrollback_lines = o_.scrollback;
            ao.term.scrollback_max_bytes = o_.pane.scrollback_bytes;
            ao.close_reason = pane_closed_ && !delete_on_end_ ? "exited" : "closed";
            ao.locks_held = true;
            ao.before_remove = [this] {
                // Close the journal's file and the lock before removing the folder (Windows keeps
                // open files). The writer itself stays: the ticker and connection threads may reach it.
                if (journal_) journal_->close();
                host_lock_.reset();
            };
            auto r = archive_session(state_dir_, ao);
            // On failure the folder stays: the GUI's sweep archives it later.
            if (!r) log::error("history", "archive of " + o_.id.str() + ": " + r.error().what);
        } else if (delete_folder) {
            // Close the journal's file before removing the folder (Windows keeps open files).
            // The writer itself stays: the ticker and connection threads may still reach it.
            if (journal_) journal_->close();
            host_lock_.reset();
            (void)os::remove_tree(state_dir_);
        } else {
            record_.updated_unix_ms = os::unix_ms();
            (void)write_recovery_record(state_dir_, record_);
        }
    }
    // Let the writers drain what is queued (EXIT_STATUS, a kill's answer), then close the
    // connections. The bound only costs when something is left: a loaded machine (or valgrind)
    // needed more than the 500 ms it was.
    const auto deadline = Clock::now() + 3s;
    for (;;) {
        bool empty = replies_due_.load() == 0;
        {
            std::lock_guard lk(mu_);
            for (auto& c : clients_) {
                std::lock_guard ql(c->qmu);
                // A frame the writer took is not in q any more: wait for its write too.
                if ((!c->q.empty() || c->sending) && !c->closed) empty = false;
            }
        }
        if (empty || Clock::now() > deadline) break;
        std::this_thread::sleep_for(5ms);
    }
    {
        std::lock_guard lk(mu_);
        for (auto& c : clients_) c->conn->shutdown();
    }
    os::leak_report_at_exit();   // tests: what is live stays reachable (the Host is on main's stack)
    hang_at_detach_if_asked();
    os::exit_now(0);
}

void Host::on_shutdown(bool final, bool end_tree) {
    // One final save: a second request (a signal during a suspend) waits for the exit.
    static std::atomic<bool> once{false};
    if (final && once.exchange(true)) {
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    log::info("host", end_tree ? "suspend requested: saving history"
                      : final  ? "end of session requested: saving history"
                               : "end-session query: saving history");
    capture_agent();   // capture at quit: a new agent is taken, a gone one keeps its record (grace)
    {
        std::lock_guard sl(save_mu_);
        if (journal_) (void)journal_->flush();
    }
    if (o_.history) (void)write_checkpoint();
    write_record_now();
    if (!final) return;
    stop_store(std::nullopt);   // a later --restore-from continues the series
    stopping_ = true;
    if (listener_) listener_->close();
    if (int_listener_) int_listener_->close();
    reg_->remove(o_.id);
    if (end_tree) {
        // Programs that ignore SIGHUP (or outlive their console) must not stay behind. Bounded:
        // the PTY lock may be held by a stuck write, so a helper takes it while we wait at most
        // a moment.
        std::thread([this] {
            std::lock_guard pl(pty_mu_);
            if (pty_) (void)pty_->signal(pty::PtySignal::Kill);
        }).detach();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    // The shell gets SIGHUP (POSIX) or its console closes (Windows) when we exit.
    os::leak_report_at_exit();
    hang_at_detach_if_asked();
    os::exit_now(0);
}

// ------------------------------------------------------------------------------- PTY input

void Host::push_input(std::span<const std::byte> bytes, bool from_terminal) {
    if (bytes.empty()) return;
    std::unique_lock lk(in_mu_);
    if (!from_terminal) {
        // Backpressure: the client's reader thread waits; the client queues, then gets Busy.
        in_cv_.wait(lk, [&] { return in_stop_ || in_bytes_ < kMaxInputQueue; });
    }
    if (in_stop_) return;
    in_q_.emplace_back(bytes.begin(), bytes.end());
    in_bytes_ += bytes.size();
    in_cv_.notify_all();
}

void Host::pty_writer() {
    std::unique_lock lk(in_mu_);
    for (;;) {
        in_cv_.wait(lk, [&] { return in_stop_ || !in_q_.empty(); });
        if (in_stop_) return;
        std::vector<std::byte> chunk = std::move(in_q_.front());
        in_q_.pop_front();
        lk.unlock();
        std::size_t off = 0;
        bool failed = false;
        while (off < chunk.size() && !failed && !stopping_) {
            Result<std::size_t> n = [&] {
                std::lock_guard pl(pty_mu_);
                return pty_->write(std::span<const std::byte>(chunk).subspan(off));
            }();
            if (!n) {
                failed = true;
            } else if (*n == 0) {
                std::this_thread::sleep_for(2ms);
            } else {
                off += *n;
            }
        }
        lk.lock();
        in_bytes_ -= chunk.size();
        if (failed) {
            for (auto& q : in_q_) in_bytes_ -= q.size();
            in_q_.clear();
        }
        in_cv_.notify_all();
    }
}

// ------------------------------------------------------------------------------- clients

void Host::accept_loop(ipc::Listener* l) {
    for (;;) {
        auto s = l->accept();
        if (!s) {
            if (s.error().code == Errc::lost || stopping_) return;
            log::warn("host", "accept: " + s.error().what);
            std::this_thread::sleep_for(50ms);
            continue;
        }
        auto c = std::make_shared<Client>();
        c->conn = std::make_unique<Conn>(std::move(*s));
        {
            std::lock_guard lk(mu_);
            c->id = next_client_id_++;
        }
        client_threads_ += 2;
        std::thread(&Host::client_writer, this, c).detach();
        std::thread(&Host::client_reader, this, c).detach();
    }
}

void Host::enqueue(Client& c, std::vector<std::byte> frame) {
    bool lagging = false;
    bool was_empty = false;
    {
        std::lock_guard ql(c.qmu);
        if (c.closed) return;
        was_empty = c.q.empty();
        c.qbytes += frame.size();
        c.q.push_back(std::move(frame));
        lagging = c.live && c.qbytes > kMaxClientQueue;
        if (lagging) {
            // The client cannot keep up: drop its queue and send a fresh snapshot.
            c.q.clear();
            c.qbytes = 0;
        }
    }
    if (lagging) {
        std::vector<std::byte> f;
        proto::encode(proto::Resync{proto::ResyncReason::Lag}, f);
        {
            std::lock_guard ql(c.qmu);
            c.qbytes += f.size();
            c.q.push_back(std::move(f));
        }
        send_snapshot(c, true);
    }
    // The writer sleeps only on an empty queue (it checks under qmu): a wake per frame cost a
    // futex call per output chunk under a flood.
    if (was_empty || lagging) c.qcv.notify_one();
}

void Host::broadcast(const std::vector<std::byte>& frame) {
    for (auto& c : clients_) {
        if (c->live) enqueue(*c, frame);
    }
}

void Host::send_snapshot(Client& c, bool resync) {
    struct Sink final : vt::SnapshotChunkSink {
        Client& c;
        uint32_t id;
        uint64_t seq;
        uint8_t extra;
        uint32_t index = 0;
        Sink(Client& cl, uint32_t i, uint64_t s, uint8_t e) : c(cl), id(i), seq(s), extra(e) {}
        void chunk(std::span<const std::byte> bytes, bool last) override {
            proto::SnapshotChunk ch;
            ch.snapshot_id = id;
            ch.index = index++;
            ch.flags = static_cast<uint8_t>(extra | (last ? proto::kSnapLast : 0));
            ch.seq = seq;
            ch.major = vt::kSnapshotMajor;
            ch.minor = vt::kSnapshotMinor;
            ch.data = bytes;
            std::vector<std::byte> f;
            proto::encode(ch, f);
            std::lock_guard ql(c.qmu);
            if (c.closed) return;
            c.qbytes += f.size();
            c.q.push_back(std::move(f));
        }
    } sink(c, next_snapshot_id_++, term_->stream_offset(), resync ? proto::kSnapResync : 0);
    (void)term_->snapshot(vt::SnapshotOptions{}, sink);
    c.live = true;
    c.qcv.notify_one();
}

int Host::gui_clients_locked() const {
    int n = 0;
    for (auto& c : clients_) n += (c->attached && c->role == proto::Role::Gui) ? 1 : 0;
    return n;
}

void Host::apply_resize(const proto::Resize& s) {
    if (s.cols == 0 || s.rows == 0) return;
    const vt::GridSize cur = term_->size();
    if (cur.cols == s.cols && cur.rows == s.rows) return;
    const vt::GridSize g{s.cols, s.rows};
    term_->resize(g);
    {
        std::lock_guard pl(pty_mu_);
        (void)pty_->resize(pty::GridSize{s.cols, s.rows, s.px_w, s.px_h});
    }
    const uint64_t seq = term_->stream_offset();
    const std::byte payload[4] = {std::byte(s.cols & 0xFF), std::byte(s.cols >> 8), std::byte(s.rows & 0xFF),
                                  std::byte(s.rows >> 8)};
    journal_append(journal::Kind::Resize, seq, payload);
    if (journal_) journal_->set_size(s.cols, s.rows);
    record_.cols = s.cols;
    record_.rows = s.rows;
    mark_record_dirty();
    std::vector<std::byte> f;
    proto::encode(proto::Resized{s, seq}, f);
    broadcast(f);
}

void Host::set_leader(const std::shared_ptr<Client>& c) {
    auto old = leader_.lock();
    if (old == c) return;
    leader_ = c;
    std::vector<std::byte> f;
    if (old) {
        proto::encode(proto::Leader{false, c ? c->id : 0}, f);
        enqueue(*old, f);
    }
    if (c) {
        f.clear();
        proto::encode(proto::Leader{true, c->id}, f);
        enqueue(*c, f);
        apply_resize(c->size);
    }
}

proto::ProcessInfo Host::process_info_locked(const Result<pty::Pid>& fg) {
    proto::ProcessInfo pi;
    pi.host_pid = os::current_pid();
    pi.host_start = start_time_;
    const auto& ci = pty_->containment();
    pi.root_pid = ci.root_pid;
    pi.root_start = ci.root_start_time;
    pi.agent_pid = ci.agent_pid;
    pi.posix_sid = ci.posix_sid;
    pi.tty_dev = ci.tty_dev;
    pi.containment_kind = static_cast<uint8_t>(ci.kind);
    pi.containment_handle = ci.handle;
    if (fg) {
        pi.foreground_pid = *fg;
        pi.foreground_is_shell = *fg == ci.root_pid;
    }
    if (auto ids = pty_->process_ids()) pi.children = *ids;
    pi.cwd = cwd_.cwd();
    pi.cwd_source = std::string(to_string(cwd_.source()));
    pi.backend = record_.backend;
    pi.backend_note = backend_note_;
    pi.shell_kind = std::string(pty::to_string(pty::classify_shell(record_.shell).kind));
    pi.last_input_ns = last_input_ns_;
    pi.reclaims = reclaims_.load();
    pi.heap_trims = heap_trims_.load();
    if (pi.reclaims) pi.last_reclaim = last_reclaim_asked_ ? "asked" : "idle";
    if (sleeping_ && asleep_ && asleep_shown_) {
        pi.asleep = asleep_->agent;
        pi.asleep_since = asleep_since_;
        pi.asleep_memory = asleep_memory_;
        pi.wake_error = wake_error_;
        pi.asleep_title = asleep_title_;
    }
    pi.hibernations = hibernations_.load();
    pi.agent_twin_pid = agent_twin_.load();
    pi.heap_in_use = os::heap_in_use();
    if (auto a = agent_record_from_json(record_.agent)) {
        pi.saved_agent = a->agent;
        pi.saved_agent_session = a->session_id;
        pi.saved_agent_dir = a->directory;
    }
    pi.agent_restore = record_.agent_restore;
    return pi;
}

// The shell's foreground process. Under neither lock: ConPTY answers it (AttachConsole) only while
// it can write its output, and the output reader needs mu_; and while the console starts on a busy
// machine it takes seconds, which a kill waiting for pty_mu_ must not (PtyProcess::foreground_pid
// runs alongside the other calls).
Result<pty::Pid> Host::foreground() {
    (void)KT_FAULT_POINT("host.foreground");
    return pty_->foreground_pid();
}

proto::ProcessInfo Host::process_info_full() {
    proto::ProcessInfo pi;
    Result<pty::Pid> fg = foreground();
    {
        std::lock_guard lk(mu_);
        pi = process_info_locked(fg);
    }
    const ProcReader read = make_proc_reader();
    if (auto f = read(pi.root_pid)) pi.shell_image = f->image;
    if (pi.shell_image.empty()) pi.shell_image = image_name(record_.shell);
    if (pi.foreground_pid && !pi.foreground_is_shell) pi.foreground_chain = foreground_chain(pi.root_pid, pi.foreground_pid);
    return pi;
}

// ------------------------------------------------------------------------------- agents

void Host::capture_agent() {
    if (!keeper_) return;
    // A sleeping agent keeps its record: the shell at the prompt is not the user's choice.
    if (sleeping_) return;
    if (!keeper_->settings().restore) {
        std::lock_guard lk(mu_);
        if (!record_.agent.is_null()) {
            record_.agent = json::Value::null();
            mark_record_dirty();
        }
        return;
    }
    if (ended_) return;
    const proto::ProcessInfo pi = process_info_full();
    std::optional<agents::AgentResume> current;
    {
        std::lock_guard lk(mu_);
        current = agent_record_from_json(record_.agent);
    }
    auto next = keeper_->capture(pi, current);
    {
        // "Forget agent session": the same session is not taken again while it runs.
        std::lock_guard lk(mu_);
        if (next && !agent_forgotten_.empty()) {
            if (next->session_id == agent_forgotten_) next.reset();
            else agent_forgotten_.clear();
        }
    }
    std::lock_guard lk(mu_);
    if (next == current) {
        agent_gone_ms_ = 0;
        return;
    }
    uint64_t now = os::unix_ms();
    if (!next && current) {
        // Gone: the record stays for kAgentGoneGraceMs (a shutdown ends the host within it).
        if (agent_gone_ms_ == 0) agent_gone_ms_ = now;
        if (now - agent_gone_ms_ < kAgentGoneGraceMs) return;
        now = agent_gone_ms_;   // its run ended when it went
    }
    agent_gone_ms_ = 0;
    log_agent_run(current, next, now);
    record_.agent = agent_record_to_json(next);
    mark_record_dirty();
    log::info("agents", "session " + o_.id.str() + ": agent record " +
                            (next ? next->agent + " " + next->session_id + " in " + next->directory : std::string("cleared")));
}

void Host::log_agent_run(const std::optional<agents::AgentResume>& before, const std::optional<agents::AgentResume>& after,
                         uint64_t now) {
    const auto same = [](const agents::AgentResume& a, const AgentRun& r) {
        return a.agent == r.agent && a.session_id == r.conversation;
    };
    if (before && (!after || after->agent != before->agent || after->session_id != before->session_id)) {
        for (auto it = record_.agent_runs.rbegin(); it != record_.agent_runs.rend(); ++it) {
            if (same(*before, *it) && !it->ended_ms) {
                it->ended_ms = now;
                break;
            }
        }
    }
    if (after && (record_.agent_runs.empty() || !same(*after, record_.agent_runs.back()) || record_.agent_runs.back().ended_ms)) {
        if (before && after->agent == before->agent && after->session_id == before->session_id) return;
        AgentRun run;
        run.agent = after->agent;
        run.conversation = after->session_id;
        run.cwd = after->directory;
        run.args = after->arguments;
        run.started_ms = now;
        record_.agent_runs.push_back(std::move(run));
        // Bounded: a pane that runs agents for months keeps its newest runs.
        if (record_.agent_runs.size() > 1000) record_.agent_runs.erase(record_.agent_runs.begin());
    }
}

void Host::make_keeper() {
    AgentPane pane;
    pane.process_info = [this]() -> std::optional<proto::ProcessInfo> {
        if (stopping_ || ended_) return std::nullopt;
        return process_info_full();
    };
    pane.type = [this](std::string_view text) {
        if (stopping_ || ended_) return false;
        push_input(std::as_bytes(std::span(text.data(), text.size())), true);
        return true;
    };
    pane.last_input_ns = [this] { return last_input_ns_.load(); };
    pane.cancelled = [this] { return stopping_.load() || ended_ || wake_cancel_.load(); };
    keeper_ = std::make_unique<AgentKeeper>(o_.agents, std::move(pane));
    context_ = std::make_unique<AgentContextKeeper>(o_.agents);
    context_->set_private(o_.private_pane);
    context_->on_wake = [this] { wake_agents(); };
}

void Host::agents_loop() {
    {
        // agents.* apply live.
        config::ConfigService::Options so;
        so.load = load_options(o_.config_file, o_.sets);
        if (auto svc = config::ConfigService::open(std::move(so))) {
            cfg_svc_ = std::move(*svc);
            reclaim_after_ms_ = cfg_svc_->current().session_reclaim_after();
            cfg_subs_.push_back(cfg_svc_->subscribe("session.reclaim_after", [this](const config::Config& c, const config::ConfigDelta&) {
                reclaim_after_ms_ = c.session_reclaim_after();
            }));
            cfg_subs_.push_back(cfg_svc_->subscribe("agents.", [this](const config::Config& c, const config::ConfigDelta&) {
                keeper_->set_settings(agent_settings(c));
                std::lock_guard lk(agents_mu_);
                context_settings_ = agent_settings(c);
                agents_wake_ = true;
                agents_cv_.notify_all();
            }));
        }
    }
    // delay=<ms>: the restored shell has started (and set its title) before this decision.
    (void)KT_FAULT_POINT("host.agents.restore");
    if (restore_agent_) {
        uint64_t since = 0, memory = 0;
        std::string slept_title, title;
        {
            std::lock_guard lk(mu_);
            since = record_.asleep_since;
            memory = record_.asleep_memory;
            slept_title = record_.asleep_title;   // it slept before the restore: its name then
            title = restored_title_;              // else the restored record's: it has not run since
        }
        const std::string lazy = o_.resume_run ? std::string() : lazy_restore_reason();
        if (since != 0 && !o_.resume_run) {
            // It slept when its host ended: it sleeps on, and the first key starts it.
            enter_sleep(*restore_agent_, since, memory, "it slept before the restore",
                        slept_title.empty() ? title : slept_title);
        } else if (!lazy.empty()) {
            // No window shows it and it sat idle: it comes back asleep, the first key starts it.
            enter_sleep(*restore_agent_, unix_now_s(), 0, lazy, title);
        } else {
            const uint64_t input_mark = last_input_ns_.load();
            const std::string outcome = keeper_->restore(*restore_agent_, o_.id.str());
            // A restore that did not get the agent going (the shell was slow to start, a busy
            // machine after a reboot) leaves the pane asleep once its shell waits idle: the
            // first key tries again. Not when the user typed, or the agent cannot start here.
            const bool later = AgentKeeper::retry_later(outcome);
            const bool retry = later || outcome == "the pane has no foreground process" ||
                               outcome == "the pane runs another program" || outcome == "the shell is not idle" ||
                               outcome == "not ready in time";
            if (retry) {
                const auto deadline = Clock::now() + 120s;
                while (!stopping_ && !ended_ && Clock::now() < deadline && last_input_ns_.load() == input_mark) {
                    const proto::ProcessInfo pi = process_info_full();
                    if (AgentKeeper::idle_shell(pi)) {
                        enter_sleep(*restore_agent_, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                                                                std::chrono::system_clock::now().time_since_epoch())
                                                                                .count()),
                                    0, "the restore ended with: " + outcome, title, later ? outcome : std::string());
                        break;
                    }
                    std::this_thread::sleep_for(500ms);
                }
            }
        }
        restore_agent_.reset();
    }
    // Capture: every agents.capture_interval, and every 2 s for 20 s after the foreground changed
    // (an agent writes its session file shortly after it starts).
    uint32_t last_fg = 0;
    auto last_capture = Clock::now() - 24h;
    auto fast_until = Clock::now() + 20s;
    capture_agent();
    // Context telemetry: the chain again on a foreground change and every 10 s (every 2 s while
    // the fast capture window is open), the file on every wake; AGENT_CONTEXT at most once a second.
    auto last_chain = Clock::now() - 24h;
    auto last_sent = Clock::now() - 24h;
    uint32_t ctx_fg = UINT32_MAX;
    bool ctx_dirty = false;
    // agents.hibernate: a spell without input or output; the next try while the agent does not
    // qualify (it runs a shell, it is busy) comes 30 s later, and its reason is logged once.
    // Output counts only while the agent does not say it waits at its prompt (asked at most every
    // 30 s): an idle Claude Code redraws "Checking for updates" every 30 min, which kept every
    // pane awake.
    uint64_t seen_output = 0, seen_input = last_input_ns_.load();
    auto last_activity = Clock::now();
    auto next_hibernate_try = Clock::now();
    bool hibernate_said = false;
    bool output_counts = true;
    auto output_asked = Clock::now() - 24h;
    while (!stopping_ && !ended_) {
        std::optional<AgentSettings> ctx_settings;
        {
            std::unique_lock lk(agents_mu_);
            agents_cv_.wait_for(lk, 1s, [&] { return agents_wake_; });
            agents_wake_ = false;
            ctx_settings.swap(context_settings_);
        }
        if (stopping_ || ended_) break;
        if (resume_now_.exchange(false)) {
            std::optional<agents::AgentResume> rec;
            {
                std::lock_guard lk(mu_);
                rec = agent_record_from_json(record_.agent);
            }
            // The restore steps of a respawn: wait for an idle shell, type the line, watch.
            wake_cancel_ = false;
            if (rec) (void)keeper_->restore(*rec, o_.id.str());
        }
        // A wake starts a quiet spell of its own (the Wake button types nothing), and the
        // agent's output is asked about again.
        bool woke = false;
        if (wake_now_.exchange(false) && sleeping_) {
            wake_agent();
            woke = true;
        }
        {
            const auto t = Clock::now();
            uint64_t out = 0;
            {
                std::lock_guard lk(mu_);
                out = output_total_;
            }
            const uint64_t in = last_input_ns_.load();
            if (woke) output_asked = t - 24h;
            bool active = woke || in != seen_input;
            if (!active && out != seen_output) {
                if (t - output_asked >= 30s) {
                    output_asked = t;
                    output_counts = !output_of_idle_agent();
                }
                active = output_counts;
            }
            seen_output = out;
            seen_input = in;
            const AgentSettings s = keeper_->settings();
            if (active) {
                last_activity = t;
                next_hibernate_try = t;
                hibernate_said = false;
                note_activity(s);
            }
            if (hibernate_now_.exchange(false)) {
                if (!sleeping_) (void)hibernate_agent("asked", hibernate_said);
            } else if (!sleeping_ && s.restore && s.hibernate && t - last_activity >= s.hibernate_after && t >= next_hibernate_try) {
                if (!hibernate_agent("idle", hibernate_said)) next_hibernate_try = t + 30s;
            }
        }
        if (ctx_settings) {
            context_->set_settings(*ctx_settings);
            last_chain = Clock::now() - 24h;
        }
        uint32_t fg = 0;
        if (auto f = foreground()) fg = *f;
        const auto now = Clock::now();
        if (fg != last_fg) {
            last_fg = fg;
            fast_until = now + 20s;
        }
        const auto period = now < fast_until ? std::chrono::milliseconds(2000) : keeper_->settings().capture_interval;
        if (now - last_capture >= period) {
            last_capture = now;
            capture_agent();
        }
        {
            const bool chain_due = fg != ctx_fg || now - last_chain >= (now < fast_until ? 2s : 10s);
            std::optional<proto::ProcessInfo> pi;
            if (chain_due) {
                ctx_fg = fg;
                last_chain = now;
                pi = process_info_full();
                check_agent_twin(*pi);
            }
            if (context_->tick(pi ? &*pi : nullptr, static_cast<int64_t>(os::unix_ms()))) ctx_dirty = true;
            if (ctx_dirty && Clock::now() - last_sent >= 1s) {
                ctx_dirty = false;
                last_sent = Clock::now();
                std::vector<std::byte> out;
                proto::encode(context_->current(), out);
                std::lock_guard lk(mu_);
                broadcast(out);
            }
        }
    }
}

void Host::check_agent_twin(const proto::ProcessInfo& pi) {
    const uint32_t twin = keeper_->agent_twin(pi, [](uint32_t pid) { return os::process_start_time(pid); });
    const uint32_t was = agent_twin_.exchange(twin);
    if (twin == was) return;
    if (twin) {
        log::warn("agents", "agent twin: the agent of " + o_.id.str() + " runs a conversation that process " +
                                std::to_string(twin) + " started first");
    } else {
        log::info("agents", "agent twin: " + o_.id.str() + " runs its conversation alone again");
    }
}

bool Host::output_of_idle_agent() {
    std::optional<agents::AgentResume> rec;
    {
        std::lock_guard lk(mu_);
        rec = agent_record_from_json(record_.agent);
    }
    if (!rec) return false;
    const auto busy = keeper_->agent_busy(process_info_full(), *rec);
    return busy && !*busy;
}

bool Host::hibernate_agent(const char* why, bool& said) {
    std::optional<agents::AgentResume> rec;
    {
        std::lock_guard lk(mu_);
        rec = agent_record_from_json(record_.agent);
    }
    if (!rec || ended_) return false;
    const std::string prefix = "agent hibernate: " + rec->agent + " " + rec->session_id + " in " + o_.id.str() + ": ";
    auto not_now = [&](const std::string& reason) {
        if (!said) log::info("agents", prefix + "not now: " + reason);
        said = true;
        return false;
    };
    if (!keeper_->settings().restores(rec->agent)) return not_now("restore is off for " + rec->agent);
    const proto::ProcessInfo pi = process_info_full();
    const auto agent = keeper_->idle_agent(pi, *rec);
    if (!agent) return not_now("the agent is not waiting at its prompt");
    std::vector<std::string> kids;
    for (const auto& c : child_processes(agent->pid)) kids.push_back(c.image);
    if (auto sh = AgentKeeper::blocking_child(kids)) return not_now("it runs " + *sh);
    {
        std::lock_guard lk(mu_);
        asleep_ = rec;
        asleep_shown_ = false;
        wake_error_.clear();
        asleep_title_ = last_title_;   // before the agent ends and clears it
    }
    {
        std::lock_guard hl(hold_mu_);
        held_.clear();
    }
    sleeping_ = true;   // from here the keys are held for the agent
    const uint64_t start = os::process_start_time(agent->pid);
    const uint64_t memory = tree_memory_probe() ? tree_memory_probe()(agent->pid) : 0;
    if (auto r = os::end_process(agent->pid, start, 10s); !r) {
        sleeping_ = false;
        {
            std::lock_guard lk(mu_);
            asleep_.reset();
        }
        std::string held;
        {
            std::lock_guard hl(hold_mu_);
            held.swap(held_);
        }
        if (!held.empty()) push_input(std::as_bytes(std::span(held.data(), held.size())), true);
        log::warn("agents", prefix + "could not end it: " + r.error().what);
        said = true;
        return false;
    }
    ++hibernations_;
    log::info("agents", prefix + "ended (" + why + "); the first key starts it again");
    {
        std::lock_guard lk(mu_);
        asleep_shown_ = true;
        asleep_since_ = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        asleep_memory_ = memory;
        record_.asleep_since = asleep_since_;
        record_.asleep_memory = memory;
        record_.asleep_title = asleep_title_;
        mark_record_dirty();
    }
    return true;
}

std::string Host::lazy_restore_reason() {
    const AgentSettings s = keeper_->settings();
    if (o_.shown || !s.hibernate || s.restore_awake_within.count() <= 0) return {};
    uint64_t active = 0;
    {
        std::lock_guard lk(mu_);
        active = record_.active_unix;
    }
    if (active == 0) return {};   // an older record: unknown, it resumes
    const uint64_t now = unix_now_s();
    const uint64_t idle_s = now > active ? now - active : 0;
    if (static_cast<int64_t>(idle_s) * 1000 < s.restore_awake_within.count()) return {};
    return "no window shows it and it was idle " + std::to_string(idle_s / 60) + " min " + std::to_string(idle_s % 60) +
           " s before the restore";
}

void Host::note_activity(const AgentSettings& s) {
    const int64_t within = s.restore_awake_within.count();
    const uint64_t step_s = within > 0 ? static_cast<uint64_t>(std::clamp<int64_t>(within / 4, 1000, 60'000) / 1000) : 60;
    const uint64_t now = unix_now_s();
    std::lock_guard lk(mu_);
    if (record_.active_unix != 0 && now < record_.active_unix + step_s) return;
    record_.active_unix = now;
    mark_record_dirty();
}

void Host::enter_sleep(const agents::AgentResume& rec, uint64_t since, uint64_t memory, const std::string& why,
                       const std::string& title, const std::string& wake_error) {
    {
        std::lock_guard hl(hold_mu_);
        held_.clear();
        sleeping_ = true;   // from here the keys are held for the agent
    }
    {
        std::lock_guard lk(mu_);
        asleep_ = rec;
        asleep_shown_ = true;
        asleep_since_ = since;
        asleep_memory_ = memory;
        wake_error_ = wake_error;
        asleep_title_ = title;
        record_.asleep_title = title;
        record_.asleep_since = since;
        record_.asleep_memory = memory;
        mark_record_dirty();
    }
    log::info("agents", "agent sleep: " + rec.agent + " " + rec.session_id + " in " + o_.id.str() + ": " + why +
                            "; the first key starts it");
}

std::size_t Host::release_held(bool deliver, std::string_view why) {
    std::size_t n = 0;
    std::optional<agents::AgentResume> rec;
    {
        std::lock_guard hl(hold_mu_);
        if (!sleeping_) return 0;
        n = held_.size();
        if (n && deliver) {
            last_input_ns_ = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
            push_input(std::as_bytes(std::span(held_.data(), held_.size())), true);
        }
        held_.clear();
        sleeping_ = false;   // a reader that saw it set waits on hold_mu_ and sends its keys after
    }
    {
        std::lock_guard lk(mu_);
        rec = asleep_;
        asleep_.reset();
        asleep_shown_ = false;
        wake_error_.clear();
        asleep_title_.clear();
        record_.asleep_since = record_.asleep_memory = 0;
        record_.asleep_title.clear();
        mark_record_dirty();
    }
    const std::string who = rec ? rec->agent + " " + rec->session_id : std::string("the agent");
    log::info("agents", "agent wake: " + who + " in " + o_.id.str() + ": input released (" + std::string(why) + "), " +
                            std::to_string(n) + " held bytes " + (deliver ? "sent to it" : "dropped"));
    return n;
}

void Host::wake_agent() {
    std::optional<agents::AgentResume> rec;
    {
        std::lock_guard lk(mu_);
        rec = asleep_;
    }
    wake_cancel_ = false;
    std::string outcome = "nothing asleep";
    if (rec) {
        // The hold ends kWakeAskGrace after the agent runs when it is not ready by then (it asks
        // its user something first, as Claude Code does for a long session: the held keys,
        // typed blind, must not answer that), and after kWakeHoldMax whatever happens. A ready
        // agent gets the held keys (the end of this function).
        std::mutex gm;
        std::condition_variable gcv;
        bool done = false;
        std::optional<Clock::time_point> ran;
        std::thread guard([&] {
            const auto deadline = Clock::now() + kWakeHoldMax;
            std::unique_lock gl(gm);
            for (;;) {
                const auto until = ran ? std::min(deadline, *ran + kWakeAskGrace) : deadline;
                if (gcv.wait_until(gl, until, [&] { return done; })) return;
                if (Clock::now() < until) continue;   // `ran` was set: a new deadline
                (void)release_held(false, ran && Clock::now() < deadline
                                              ? "the agent runs but asks something first"
                                              : "the agent was not ready in " + std::to_string(kWakeHoldMax.count()) + " s");
                return;
            }
        });
        outcome = keeper_->restore(*rec, o_.id.str(), [&] {
            {
                std::lock_guard gl(gm);
                ran = Clock::now();
            }
            gcv.notify_all();
        });
        {
            std::lock_guard gl(gm);
            done = true;
        }
        gcv.notify_all();
        guard.join();
    }
    const bool up = outcome == "ready" || outcome == "already running";
    // A cause the user fixes outside the pane (a disk that is not mounted, the agent not on
    // PATH): it sleeps on with its record, says why, and the next key tries again. The keys typed
    // for it are dropped. Not when the hold has ended already (the keys go to the shell).
    if (rec && !up && AgentKeeper::retry_later(outcome)) {
        std::size_t n = 0;
        bool still = false;
        {
            std::lock_guard hl(hold_mu_);
            still = sleeping_;
            if (still) {
                n = held_.size();
                held_.clear();
            }
        }
        if (still) {
            {
                std::lock_guard lk(mu_);
                wake_error_ = outcome;
            }
            log::info("agents", "agent wake: " + rec->agent + " " + rec->session_id + " in " + o_.id.str() +
                                    ": it sleeps on (" + outcome + "), " + std::to_string(n) + " held bytes dropped");
            return;
        }
    }
    std::size_t dropped = 0;
    {
        // The held keys go first, then sleeping_ ends: a reader that saw it set waits here and
        // sends its keys after them.
        std::lock_guard hl(hold_mu_);
        if (!held_.empty()) {
            if (up) {
                last_input_ns_ = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
                push_input(std::as_bytes(std::span(held_.data(), held_.size())), true);
            } else {
                dropped = held_.size();   // typed for the agent: the shell must not run it
            }
            held_.clear();
        }
        sleeping_ = false;
    }
    {
        std::lock_guard lk(mu_);
        asleep_.reset();
        asleep_shown_ = false;
        wake_error_.clear();
        asleep_title_.clear();
        record_.asleep_since = record_.asleep_memory = 0;
        record_.asleep_title.clear();
        mark_record_dirty();
    }
    if (dropped && rec) {
        log::info("agents", "agent hibernate: " + rec->agent + " " + rec->session_id + " in " + o_.id.str() + ": " +
                                std::to_string(dropped) + " bytes typed while it slept dropped (" + outcome + ")");
    }
    capture_agent();
}

void Host::client_writer(std::shared_ptr<Client> c) {
    // Frames queued meanwhile go out in one write, up to kWriteBatch: an output frame is one PTY
    // read (about 1 KiB on macOS), and a write per frame was a syscall per KiB under a flood.
    // The batch buffer is kept while frames flow and freed after a quiet moment.
    constexpr std::size_t kWriteBatch = 64 * 1024;
    std::vector<std::byte> batch;
    for (;;) {
        std::vector<std::byte> f;
        {
            std::unique_lock ql(c->qmu);
            auto ready = [&] { return c->closed || !c->q.empty(); };
            if (!c->qcv.wait_for(ql, std::chrono::seconds(2), ready)) {
                std::vector<std::byte>().swap(batch);
                c->qcv.wait(ql, ready);
            }
            if (c->q.empty()) break;
            f = std::move(c->q.front());
            c->q.pop_front();
            c->qbytes -= f.size();
            if (!c->q.empty() && f.size() + c->q.front().size() <= kWriteBatch) {
                batch.assign(f.begin(), f.end());
                while (!c->q.empty() && batch.size() + c->q.front().size() <= kWriteBatch) {
                    const std::vector<std::byte>& g = c->q.front();
                    batch.insert(batch.end(), g.begin(), g.end());
                    c->qbytes -= g.size();
                    c->q.pop_front();
                }
                f.swap(batch);   // f sends; batch keeps the old frame's buffer for the next time
            }
            c->sending = f.size();
        }
        const bool sent = static_cast<bool>(c->conn->send(f));
        if (f.capacity() >= batch.capacity()) f.swap(batch);   // the bigger buffer stays for batching
        f = {};
        {
            std::lock_guard ql(c->qmu);
            c->sending = 0;
        }
        if (!sent) {
            c->conn->shutdown();
            break;
        }
    }
    {
        std::lock_guard ql(c->qmu);
        c->closed = true;
        c->q.clear();
    }
    --client_threads_;
}

std::size_t Host::client_bytes_pending() {
    std::vector<std::shared_ptr<Client>> cs;
    {
        std::lock_guard lk(mu_);
        cs = clients_;
    }
    std::size_t n = 0;
    for (const auto& c : cs) {
        std::lock_guard ql(c->qmu);
        n += c->qbytes + c->sending;
    }
    return n;
}

void Host::client_reader(std::shared_ptr<Client> c) {
    proto::Hello mine = make_hello(proto::Role::Host, o_.id);
    {
        std::lock_guard lk(mu_);
        mine.caps.push_back("gui-clients=" + std::to_string(gui_clients_locked()));
        mine.caps.push_back("agent-context=" + std::to_string(proto::kAgentContextVersion));
    }
    auto hello = c->conn->server_handshake(mine, 5000);
    if (hello) {
        c->role = hello->role;
        std::lock_guard lk(mu_);
        clients_.push_back(c);
    }
    while (hello) {
        auto fr = c->conn->recv(-1);
        if (!fr || !*fr) break;
        const auto& p = (*fr)->payload;
        const auto type = static_cast<proto::Type>((*fr)->type);
        std::vector<std::byte> out;
        bool stop = false;
        switch (type) {
            case proto::Type::Attach: {
                proto::Attach a;
                if (!proto::decode(p, a)) break;
                std::lock_guard lk(mu_);
                if (c->attached) break;
                c->attached = true;
                c->size = a.size;
                if (c->role == proto::Role::Gui) {
                    gui_seen_ = true;
                    auto cur = leader_.lock();
                    if (!cur) {
                        set_leader(c);   // applies its size before the snapshot
                    } else {
                        proto::encode(proto::Leader{false, cur->id}, out);
                        enqueue(*c, out);
                    }
                }
                send_snapshot(*c, false);
                out.clear();
                proto::encode(proto::Cwd{cwd_.cwd(), "", std::string(to_string(cwd_.source())), term_->stream_offset()},
                              out);
                enqueue(*c, out);
                if (!term_->title().empty()) {
                    out.clear();
                    const auto t = term_->title();
                    proto::encode(proto::Title{std::string(reinterpret_cast<const char*>(t.data()), t.size()),
                                               proto::TitleSource::Osc2, term_->stream_offset()},
                                  out);
                    enqueue(*c, out);
                }
                if (context_) {
                    out.clear();
                    proto::encode(context_->current(), out);
                    enqueue(*c, out);
                }
                if (ended_) {
                    out.clear();
                    proto::ExitStatus es;
                    es.code = record_.exit_code.value_or(0);
                    es.final_seq = term_->stream_offset();
                    proto::encode(es, out);
                    enqueue(*c, out);
                }
                break;
            }
            case proto::Type::Detach: stop = true; break;
            case proto::Type::Input: {
                proto::Input in;
                if (!proto::decode(p, in)) break;
                if (!c->attached) break;
                if (sleeping_) {
                    // The agent sleeps (or is waking): the keys are for it, not for the shell.
                    bool held = false;
                    {
                        std::lock_guard hl(hold_mu_);
                        if (sleeping_) {
                            const std::size_t room = kMaxHeld - std::min(kMaxHeld, held_.size());
                            held_.append(reinterpret_cast<const char*>(in.bytes.data()), std::min(room, in.bytes.size()));
                            held = true;
                        }
                    }
                    if (held) {
                        wake_now_ = true;
                        wake_agents();
                        break;
                    }
                }
                last_input_ns_ = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
                push_input(in.bytes, false);
                break;
            }
            case proto::Type::Resize: {
                proto::Resize r;
                if (!proto::decode(p, r)) break;
                std::lock_guard lk(mu_);
                c->size = r;
                if (leader_.lock() == c) apply_resize(r);
                break;
            }
            case proto::Type::ClaimLeader: {
                std::lock_guard lk(mu_);
                if (c->attached && c->role == proto::Role::Gui) set_leader(c);
                break;
            }
            case proto::Type::SnapshotRequest: {
                std::lock_guard lk(mu_);
                if (c->attached) send_snapshot(*c, false);
                break;
            }
            case proto::Type::Ping: {
                proto::Ping ping;
                if (!proto::decode(p, ping)) break;
                proto::encode_ping(ping, true, out);
                std::lock_guard lk(mu_);
                enqueue(*c, out);
                break;
            }
            case proto::Type::AgentContextRequest: {
                proto::encode(context_ ? context_->current() : proto::AgentContext{}, out);
                std::lock_guard lk(mu_);
                enqueue(*c, out);
                break;
            }
            case proto::Type::AgentStatusline: {
                // From the relay (`keepterm --agent-statusline claude`); numbers and ids only.
                proto::AgentStatusline m;
                if (!proto::decode(p, m) || !context_) break;
                if (context_->statusline(m, static_cast<int64_t>(os::unix_ms()))) wake_agents();
                break;
            }
            case proto::Type::ProcessInfoRequest: {
                proto::encode(process_info_full(), out);
                std::lock_guard lk(mu_);
                enqueue(*c, out);
                break;
            }
            case proto::Type::Kill: {
                proto::Kill k;
                if (!proto::decode(p, k)) break;
                proto::KillResult kr;
                kr.ok = true;
                if (k.mode == proto::KillMode::Suspend) {
                    // Answer first; the save, the tree's end and the exit run on their own thread
                    // (the capture reads the process tree, which may take a moment).
                    proto::encode(kr, out);
                    {
                        std::lock_guard lk(mu_);
                        enqueue(*c, out);
                    }
                    std::thread([this] { on_shutdown(true, true); }).detach();
                    break;
                }
                {
                    std::lock_guard lk(mu_);
                    if (k.mode == proto::KillMode::KillTree || k.mode == proto::KillMode::EndHost) delete_on_end_ = true;
                }
                ++replies_due_;
                struct ReplyQueued {
                    std::atomic<int>& n;
                    ~ReplyQueued() { --n; }
                } queued{replies_due_};
                Result<void> r;
                {
                    std::lock_guard pl(pty_mu_);
                    switch (k.mode) {
                        case proto::KillMode::Hangup: r = pty_->signal(pty::PtySignal::Hangup); break;
                        case proto::KillMode::Terminate: r = pty_->signal(pty::PtySignal::Terminate); break;
                        case proto::KillMode::KillTree:
                        case proto::KillMode::EndHost: r = pty_->signal(pty::PtySignal::Kill); break;
                        case proto::KillMode::SignalPids: r = make_error(Errc::not_supported, "signal_pids"); break;
                        case proto::KillMode::Suspend: break;   // answered above
                    }
                }
                if (!r) {
                    kr.ok = false;
                    kr.detail = r.error().what;
                }
                proto::encode(kr, out);
                std::lock_guard lk(mu_);
                enqueue(*c, out);
                break;
            }
            case proto::Type::ExitAck: {
                proto::ExitAck a;
                if (!proto::decode(p, a)) break;
                std::lock_guard lk(mu_);
                c->exit_acked = true;
                if (a.pane_closed) pane_closed_ = true;
                exit_cv_.notify_all();
                break;
            }
            case proto::Type::SetOption: {
                proto::SetOption so;
                if (!proto::decode(p, so)) break;
                // The pane's agent session (the pane and sidebar menus).
                if (so.key == "agent.forget") {
                    {
                        std::lock_guard lk(mu_);
                        if (auto a = agent_record_from_json(record_.agent)) agent_forgotten_ = a->session_id;
                        record_.agent = json::Value::null();
                        mark_record_dirty();
                    }
                    // A sleeping agent is forgotten too: the pane is the shell's again.
                    wake_cancel_ = true;
                    (void)release_held(false, "its session was forgotten");
                    break;
                }
                if (so.key == "agent.restore") {
                    std::lock_guard lk(mu_);
                    record_.agent_restore = so.value == "1" || so.value == "true";
                    mark_record_dirty();
                    break;
                }
                // The resource panel's Free Memory: push the programs out now (silent either way).
                if (so.key == "memory.reclaim_now") {
                    reclaim_now_ = true;
                    break;
                }
                if (so.key == "agent.resume_now") {
                    if (sleeping_) wake_now_ = true;
                    else resume_now_ = true;
                    wake_agents();
                    break;
                }
                // A wake that holds the keys (an agent that asks its user something first, a
                // shell that is slow to start it): the keys go to the terminal again now.
                if (so.key == "agent.release_input") {
                    wake_cancel_ = true;
                    (void)release_held(false, "asked for");
                    wake_agents();
                    break;
                }
                if (so.key == "agent.hibernate_now") {
                    hibernate_now_ = true;
                    wake_agents();
                    break;
                }
                // What the history files the session under: the project by value
                // (a JSON object; empty: none) and the tab's own name.
                if (so.key == "history.project" || so.key == "history.tab_title") {
                    std::lock_guard lk(mu_);
                    if (so.key == "history.tab_title") {
                        record_.tab_title = so.value.substr(0, 256);
                    } else if (so.value.empty()) {
                        record_.project = json::Value::null();
                    } else if (auto v = json::parse(so.value); v && v->kind() == json::Value::Kind::Object) {
                        record_.project = std::move(*v);
                    } else {
                        break;
                    }
                    mark_record_dirty();
                    break;
                }
                if (so.key == "pane.private") {
                    if (context_) context_->set_private(so.value == "1" || so.value == "true");
                    wake_agents();
                    break;
                }
                std::lock_guard lk(mu_);
                vt::ThemeColors th = term_->theme();
                const auto col = parse_color(so.value);
                if (so.key == "theme.fg") {
                    th.fg = col;
                    record_.theme_fg = col ? color_hex(*col) : "";
                } else if (so.key == "theme.bg") {
                    th.bg = col;
                    record_.theme_bg = col ? color_hex(*col) : "";
                } else if (so.key == "theme.cursor") {
                    th.cursor = col;
                    record_.theme_cursor = col ? color_hex(*col) : "";
                } else {
                    break;
                }
                term_->set_theme(th);
                mark_record_dirty();
                break;
            }
            default:
                if ((*fr)->type & proto::kMustUnderstand) {
                    proto::encode(proto::ErrorMsg{proto::ErrorCode::UnknownRequiredType, "unknown type", (*fr)->type}, out);
                    std::lock_guard lk(mu_);
                    enqueue(*c, out);
                }
                break;
        }
        if (stop) break;
    }
    {
        std::lock_guard lk(mu_);
        clients_.erase(std::remove(clients_.begin(), clients_.end(), c), clients_.end());
        exit_cv_.notify_all();
        if (leader_.lock() == c || leader_.expired()) {
            leader_.reset();
            // The oldest remaining GUI client leads.
            for (auto& o : clients_) {
                if (o->attached && o->role == proto::Role::Gui) {
                    set_leader(o);
                    break;
                }
            }
        }
    }
    {
        std::lock_guard ql(c->qmu);
        c->closed = true;
    }
    c->qcv.notify_one();
    c->conn->shutdown();
    --client_threads_;
}

void Host::integration_loop() {
    for (;;) {
        auto s = int_listener_->accept();
        if (!s) {
            if (s.error().code == Errc::lost || stopping_) return;
            continue;
        }
        std::shared_ptr<ipc::Stream> st(std::move(*s));
        std::thread([this, st] {
            std::byte buf[4096];
            std::size_t total = 0;
            for (;;) {
                auto n = st->read(buf, 2000);
                if (!n || *n == 0) break;
                total += *n;
                if (total > (64u << 10)) break;   // one report is small
                std::lock_guard lk(mu_);
                term_->feed_integration(std::span<const std::byte>(buf, *n));
            }
        }).detach();
    }
}

// ------------------------------------------------------------------------------- events

void Host::title_changed(std::u8string_view t) {
    if (replaying_) return;
    const std::string s(reinterpret_cast<const char*>(t.data()), t.size());
    // The terminal calls this while it is fed, under mu_ (as record_ below): no lock here.
    last_title_ = s;
    if (record_.history) {
        record_.title = s;
        mark_record_dirty();
    }
    std::vector<std::byte> f;
    proto::encode(proto::Title{s, proto::TitleSource::Osc2, term_->stream_offset()}, f);
    broadcast(f);
}

void Host::cwd_changed(const vt::CwdReport& r) {
    if (replaying_) return;
    const std::string v(reinterpret_cast<const char*>(r.value.data()), r.value.size());
    std::optional<std::string> path;
    if (r.form == vt::CwdReport::Form::Osc7) {
        std::string host;
        path = cwd_from_osc7(v, &host);
        if (path && !host.empty() && !is_local_host(host)) return;   // ssh: a remote folder
    } else {
        path = cwd_from_osc9_9(v);
    }
    if (path) cwd_report(CwdSource::Integration, *path);
}

void Host::cwd_report(CwdSource src, const std::string& path) {
    if (!cwd_.report(src, path)) return;
    record_.cwd = cwd_.cwd();
    record_.cwd_source = std::string(to_string(cwd_.source()));
    mark_record_dirty();
    std::vector<std::byte> f;
    proto::encode(proto::Cwd{cwd_.cwd(), "", record_.cwd_source, term_->stream_offset()}, f);
    broadcast(f);
}

void Host::bell() {
    if (replaying_) return;
    std::vector<std::byte> f;
    proto::encode(proto::Bell{term_->stream_offset()}, f);
    broadcast(f);
}

void Host::command_started(std::u8string_view line) {
    // The live writer takes the commands from its own terminal (session/history_writer.h).
    if (replaying_ && catchup_) catchup_->command_started(line);
}

void Host::command_finished(std::optional<int> exit_code) {
    if (replaying_ && catchup_) catchup_->command_finished(exit_code);
}

// ------------------------------------------------------------------------------- store

Result<void> Host::lock_series(const std::string& history_id) {
    if (series_lock_) return {};
    const auto dir = platform::paths::from_utf8(os::join(os::join(paths_.state, "history"), history_id));
    if (auto r = platform::paths::make_private_dir(dir); !r) return r;
    auto l = wait_lock(dir / kSeriesLockFile, 5s);
    if (!l) return Unexpected(l.error());
    series_lock_ = std::move(*l);
    return {};
}

void Host::start_store(const std::string& shell) {
    // The host reports ready only after this: a slow step shows in the log.
    const auto t0 = std::chrono::steady_clock::now();
    const auto slow = [&](const char* what) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (ms >= 1000) log::warn("host", std::string("history store: ") + what + " took " + std::to_string(ms) + " ms");
    };
    if (auto r = lock_series(record_.history_id); !r) {
        // Another process writes the series: no store rather than two writers.
        log::warn("host", "history store: " + r.error().what);
        return;
    }
    const config::Config cfg = config::Config::load(load_options(o_.config_file, o_.sets));
    HistoryWriterOptions ho;
    ho.root = platform::paths::from_utf8(os::join(paths_.state, "history"));
    ho.session.id = record_.history_id;
    ho.session.shell = shell;
    ho.session.cwd = record_.cwd;
    ho.session.started_ms = record_.created_unix_ms;
    ho.fresh = store::fresh_options_from_config(cfg);
    ho.policy = store::policy_from_config(cfg);
    // The memory bound: the queue (ring/2), the pipe to the store thread (ring/8) and the open raw block
    // (ring/4) stay below the journal ring, so a crash never loses output the journal no longer has.
    ho.queue_bytes = std::min<std::size_t>(ho.queue_bytes, o_.ring / 2);
    ho.pipe_bytes = std::min<std::size_t>(ho.pipe_bytes, o_.ring / 8);
    ho.fresh.block_raw = std::min<uint32_t>(ho.fresh.block_raw, o_.ring / 4);
    ho.record_chunk = kJournalChunk;
    ho.journal_path = os::join(state_dir_, kJournalFile);
    ho.term.scrollback_lines = o_.scrollback;
    ho.term.scrollback_max_bytes = o_.pane.scrollback_bytes;
    ho.cwd = [this] {
        std::lock_guard lk(mu_);
        return cwd_.cwd();
    };
    ho.on_usage = [](const store::UsageEvent& e) {
        // The GUI subscribes to these for its notifications later; until then the log has them.
        if (e.type == store::UsageEvent::Type::threshold) {
            log::info("history", "usage: " + e.limit + (e.session.empty() ? "" : " " + e.session) + " at " +
                                     std::to_string(static_cast<int>(e.at.percent)) + "% (" +
                                     (e.level ? std::to_string(e.level) + "% reached" : "below 80% again") + ")");
        } else {
            log::warn("history", e.type == store::UsageEvent::Type::writes_stopped ? "usage: warm writes stopped"
                                                                                   : "usage: warm writes resumed");
        }
    };
    slow("the series lock and the config");
    auto w = HistoryWriter::start(std::move(ho), mu_, *term_);
    slow("the start");
    if (!w) {
        // The journal and the restore do not depend on the store.
        log::warn("host", "history store: " + w.error().what);
        return;
    }
    store_ = std::move(*w);
    journal_->set_tap(store_->tap());
}

void Host::stop_store(std::optional<uint64_t> ended_ms) {
    if (!store_) return;
    if (journal_) journal_->set_tap(nullptr);
    store_->stop(ended_ms);
    // The janitor is not joined: a repack in progress leaves a temp file the next pass removes.
}

// ------------------------------------------------------------------------------- saving

Result<void> Host::write_checkpoint() {
    std::lock_guard sl(save_mu_);
    if (!journal_) return {};
    std::vector<std::byte> snap;
    uint64_t seq = 0;
    bool same = false;
    // Under the terminal lock.
    const auto take = [&] {
        seq = term_->stream_offset();
        if (seq == last_checkpoint_seq_) {
            same = true;
            return;
        }
        snap = term_->snapshot();
        output_since_checkpoint_ = 0;
        last_checkpoint_ = Clock::now();
    };
    if (store_) {
        // The store gets the text and the commands up to the snapshot first; a
        // checkpoint it could not reach in time is not written (the next one is).
        if (!store_->checkpoint(take)) return {};
    } else {
        std::lock_guard lk(mu_);
        take();
    }
    if (same) return {};
    const std::string path = os::join(state_dir_, checkpoint_name(seq));
    const auto t0 = Clock::now();
    if (auto r = os::write_file_atomic(path, std::string_view(reinterpret_cast<const char*>(snap.data()), snap.size()));
        !r) {
        return r;
    }
    journal_->set_checkpoint(seq);
    (void)journal_->flush();
    last_checkpoint_seq_ = seq;
    // Keep the newest two.
    auto list = list_checkpoints(state_dir_);
    for (std::size_t i = 2; i < list.size(); ++i) (void)os::remove_file(list[i].second);
    const auto ms = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
    log::info("host", "checkpoint " + std::to_string(seq) + ": " + std::to_string(snap.size()) + " bytes, " +
                          std::to_string(ms) + " us");
    return {};
}

void Host::write_record_now() {
    RecoveryRecord copy;
    {
        std::lock_guard lk(mu_);
        record_dirty_ = false;
        record_.updated_unix_ms = os::unix_ms();
        copy = record_;
    }
    std::lock_guard sl(save_mu_);
    if (auto r = write_recovery_record(state_dir_, copy); !r) log::warn("host", "record.json: " + r.error().what);
}

void Host::reclaim_session_memory(const char* why) noexcept {
    try {
        if (reclaiming_->exchange(true)) return;   // the last one still runs
        {
            std::lock_guard lk(mu_);
            if (term_) term_->freeze_scrollback();
        }
        os::release_free_memory();
        std::string cgroup;
        std::vector<uint32_t> pids;
        if (pty_) {
            const pty::ContainmentInfo& ci = pty_->containment();
            if (ci.kind == pty::ContainmentKind::Cgroup) cgroup = ci.handle;
            if (auto ids = pty_->process_ids()) pids.assign(ids->begin(), ids->end());
        }
        last_reclaim_asked_ = std::string_view(why) == "asked";
        ++reclaims_;
        log::info("host", std::string("reclaim (") + why + "): " + std::to_string(pids.size()) + " processes" +
                              (cgroup.empty() ? "" : ", cgroup " + cgroup));
        std::thread([cgroup = std::move(cgroup), pids = std::move(pids), busy = reclaiming_] {
            os::reclaim_memory(cgroup, pids);
            busy->store(false);
        }).detach();
    } catch (...) {
        reclaiming_->store(false);
    }
}

void Host::ticker() {
    auto last_flush = Clock::now();
    auto last_record = Clock::now();
    auto last_cwd = Clock::now();
    // A flood leaves free memory in the allocator (row storage, checkpoint and resync snapshots);
    // after 2 s without output the cold scrollback pages are compressed and the free memory goes
    // back to the OS, once per flood.
    uint64_t seen_output = 0;
    auto last_output = Clock::now();
    bool released = true;
    // Frames still queued for a slow client at that moment are freed later: once the queues are
    // empty the free memory goes back again.
    bool trim_after_drain = false;
    // A snapshot for a client (attach, a lagging client's resync) also leaves free memory once
    // its queue drains, in the writer threads' arenas: it starts the 2 s again like output does.
    uint32_t seen_snapshots = 0;
    // A session without input or output for session.reclaim_after has its programs pushed out of
    // memory, once per quiet spell.
    uint64_t seen_input = last_input_ns_.load();
    auto last_activity = Clock::now();
    bool idle_reclaimed = false;
    while (!stopping_) {
        std::this_thread::sleep_for(250ms);
        if (stopping_) break;
        const auto now = Clock::now();
        if (journal_) {
            std::lock_guard sl(save_mu_);
            if (journal_) (void)journal_->pump();
        }
        if (journal_ && now - last_flush >= 30s) {
            std::lock_guard sl(save_mu_);
            if (journal_) (void)journal_->flush();
            last_flush = now;
        }
        bool want_checkpoint = false;
        bool dirty = false;
        {
            std::lock_guard lk(mu_);
            want_checkpoint = journal_ && (output_since_checkpoint_ >= o_.checkpoint_bytes ||
                                           (output_since_checkpoint_ > 0 && now - last_checkpoint_ >= o_.checkpoint_interval));
            dirty = record_dirty_;
            if (output_total_ != seen_output) {
                seen_output = output_total_;
                last_output = now;
                released = false;
                last_activity = now;
                idle_reclaimed = false;
            }
            if (next_snapshot_id_ != seen_snapshots) {
                seen_snapshots = next_snapshot_id_;
                last_output = now;
                released = false;
            }
        }
        if (const uint64_t in = last_input_ns_.load(); in != seen_input) {
            seen_input = in;
            last_activity = now;
            idle_reclaimed = false;
        }
        const std::chrono::milliseconds reclaim_after{reclaim_after_ms_.load()};
        // While one still runs the next waits (the kernel may take seconds to write to swap).
        if (reclaiming_->load()) {
        } else if (reclaim_now_.exchange(false)) {
            reclaim_session_memory("asked");
        } else if (!idle_reclaimed && reclaim_after.count() > 0 && now - last_activity >= reclaim_after) {
            idle_reclaimed = true;
            reclaim_session_memory("idle");
        }
        if (want_checkpoint) {
            if (auto r = write_checkpoint(); !r) log::warn("host", "checkpoint: " + r.error().what);
        }
        if (!released && !want_checkpoint && now - last_output >= 2s) {
            {
                std::lock_guard lk(mu_);
                if (term_) term_->freeze_scrollback();
            }
            os::release_free_memory();
            ++heap_trims_;
            released = true;
            trim_after_drain = client_bytes_pending() > 0;
        } else if (released && trim_after_drain && client_bytes_pending() == 0) {
            os::release_free_memory();
            ++heap_trims_;
            trim_after_drain = false;
        }
        if (dirty && now - last_record >= 2s) {
            write_record_now();
            last_record = now;
        }
        // cwd sources 3 and 4 while the shell reports nothing itself.
        if (now - last_cwd >= 2s) {
            last_cwd = now;
            bool integration = false;
            uint32_t fg = 0;
            {
                std::lock_guard lk(mu_);
                integration = cwd_.integration_active() || ended_;
            }
            if (!integration) {
                if (auto f = foreground()) fg = *f;
                auto q = fg ? query_process_cwd(fg) : Result<std::string>(make_error(Errc::unavailable, "no pid"));
                std::lock_guard lk(mu_);
                if (q && !q->empty()) {
#ifdef _WIN32
                    cwd_report(CwdSource::ProcessPeb, *q);
#else
                    cwd_report(CwdSource::OsQuery, *q);
#endif
                } else {
                    const std::u8string row = term_->cursor_row_text();
                    if (auto pc = parse_prompt_cwd(std::string_view(reinterpret_cast<const char*>(row.data()), row.size()));
                        pc && directory_exists(*pc)) {
                        cwd_report(CwdSource::PromptParse, *pc);
                    }
                }
            }
        }
    }
}

// ------------------------------------------------------------------------------- args

bool parse_size(const std::string& s, vt::GridSize& g) {
    const auto x = s.find('x');
    if (x == std::string::npos) return false;
    const long c = std::strtol(s.c_str(), nullptr, 10);
    const long r = std::strtol(s.c_str() + x + 1, nullptr, 10);
    if (c < 2 || r < 1 || c > 4096 || r > 4096) return false;
    g.cols = static_cast<uint16_t>(c);
    g.rows = static_cast<uint16_t>(r);
    return true;
}

}  // namespace

void set_tree_memory_probe(std::function<uint64_t(uint32_t pid)> f) { tree_memory_probe() = std::move(f); }

int host_main(int argc, char** argv, int i) {
    const bool subreaper = os::host_process_setup();
    if (!os::getenv_utf8("KEEPTERM_HOST_LOG").empty()) log::set_level(log::Level::info);
    Options o;
    o.subreaper = subreaper;
    bool have_id = false;
    bool explicit_history = false, explicit_pty = false, explicit_scrollback = false, explicit_ring = false;
    std::string bad;
    for (; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                bad = a + " needs a value";
                return {};
            }
            return argv[++i];
        };
        if (a == "--session-host") {
            auto id = SessionId::parse(next());
            if (!id) {
                bad = "bad session id";
                break;
            }
            o.id = *id;
            have_id = true;
        } else if (a == "--ready") {
            o.ready = std::strtoll(next().c_str(), nullptr, 10);
        } else if (a == "--restore-from") {
            auto id = SessionId::parse(next());
            if (!id) {
                bad = "bad --restore-from id";
                break;
            }
            o.restore_from = *id;
        } else if (a == "--restore-history") {
            o.restore_history = next();
            if (!SessionId::parse(o.restore_history)) {
                bad = "bad --restore-history id";
                break;
            }
        } else if (a == "--resume-run") {
            const std::string v = next();
            char* end = nullptr;
            const unsigned long n = std::strtoul(v.c_str(), &end, 10);
            if (v.empty() || !end || *end) bad = "bad --resume-run";
            else o.resume_run = n;
        } else if (a == "--cwd") {
            o.cwd = next();
        } else if (a == "--size") {
            if (!parse_size(next(), o.size)) bad = "bad --size";
        } else if (a == "--private") {
            o.private_pane = true;
        } else if (a == "--shown") {
            o.shown = true;
        } else if (a == "--no-history") {
            o.history = false;
            explicit_history = true;
        } else if (a == "--store") {
            o.store = true;
        } else if (a == "--no-store") {
            o.store = false;
        } else if (a == "--config") {
            o.config_file = next();
        } else if (a == "--set") {
            o.sets.push_back(next());
        } else if (a == "--env") {
            const std::string kv = next();
            const auto eq = kv.find('=');
            const std::string name = kv.substr(0, eq);
            // A plain variable name; the host's own variables stay the host's.
            const bool ok_name = !name.empty() && name.find_first_not_of(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos &&
                !(name[0] >= '0' && name[0] <= '9');
            if (eq == std::string::npos || !ok_name || name == "KEEPTERM_SESSION" || name == "KEEPTERM_HOST_LOG") {
                if (bad.empty()) bad = "bad --env " + name;
            } else {
                o.env.emplace_back(name, kv.substr(eq + 1));
            }
        } else if (a == "--journal-fallback") {
            o.journal_fallback = true;
        } else if (a.rfind("--pty=", 0) == 0) {
            const std::string v = a.substr(6);
            if (v == "auto") o.backend = pty::BackendChoice::Auto;
            else if (v == "posix") o.backend = pty::BackendChoice::Posix;
            else if (v == "conpty") o.backend = pty::BackendChoice::ConPty;
            else if (v == "agent") o.backend = pty::BackendChoice::Agent;
            else if (v == "openconsole") o.backend = pty::BackendChoice::OpenConsole;
            else bad = "bad --pty";
            explicit_pty = true;
        } else if (a == "--scrollback") {
            o.scrollback = static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 10));
            explicit_scrollback = true;
        } else if (a == "--ring") {
            o.ring = std::max<uint32_t>(journal::kMinRing, static_cast<uint32_t>(std::strtoul(next().c_str(), nullptr, 10)));
            explicit_ring = true;
        } else if (a == "--checkpoint-bytes") {
            o.checkpoint_bytes = std::max<uint64_t>(1, std::strtoull(next().c_str(), nullptr, 10));
        } else if (a == "--linger") {
            o.linger = std::chrono::milliseconds(std::strtol(next().c_str(), nullptr, 10));
        } else if (a == "--") {
            for (++i; i < argc; ++i) o.argv.emplace_back(argv[i]);
            break;
        } else {
            bad = "unknown option " + a;
        }
        if (!bad.empty()) break;
    }
    if (!have_id && bad.empty()) bad = "--session-host needs an id";
    if (!bad.empty()) {
        os::signal_ready(o.ready, "ERR " + bad);
        std::fprintf(stderr, "keepterm: %s\n", bad.c_str());
        return 2;
    }
    // The config's new-pane keys; explicit options win (session/pane_config.h).
    const config::Config cfg = config::Config::load(load_options(o.config_file, o.sets));
    for (const auto& d : cfg.diagnostics()) log::warn("config", config::format(d));
    o.pane = pane_settings(cfg);
    o.agents = agent_settings(cfg);
    if (!explicit_history) o.history = o.pane.history;
    if (!explicit_scrollback) o.scrollback = o.pane.scrollback;
    if (!explicit_ring && o.pane.history_ring) o.ring = std::max<uint32_t>(journal::kMinRing, o.pane.history_ring);
#ifdef _WIN32
    if (!explicit_pty && !o.pane.pty.empty()) {
        o.backend = o.pane.pty == "conpty"        ? pty::BackendChoice::ConPty
                    : o.pane.pty == "openconsole" ? pty::BackendChoice::OpenConsole
                                                  : pty::BackendChoice::Agent;
    }
    o.ext.openconsole = o.pane.openconsole;
#else
    (void)explicit_pty;
#endif
    int rc = 0;
    {
        Host h(std::move(o));
        rc = h.run();
    }
    os::leak_report_at_exit();
    return rc;
}

}  // namespace kt::session

#if defined(KT_FAULTS) && defined(_WIN32) && defined(_MSC_VER)
// The exe's TLS callback: ExitProcess runs it with DLL_PROCESS_DETACH, TerminateProcess does not.
#include <windows.h>
extern "C" void NTAPI kt_host_tls_detach(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_DETACH && kt::session::g_hang_at_detach.load()) ::Sleep(INFINITE);
}
#ifdef _M_IX86
#pragma comment(linker, "/INCLUDE:__tls_used")
#pragma comment(linker, "/INCLUDE:_kt_host_tls_detach_ptr")
#else
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:kt_host_tls_detach_ptr")
#endif
#pragma const_seg(".CRT$XLF")
extern "C" const PIMAGE_TLS_CALLBACK kt_host_tls_detach_ptr = kt_host_tls_detach;
#pragma const_seg()
#endif
