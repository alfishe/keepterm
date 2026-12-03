// The workspace state file: serializer, loader, validation, migration,
// and the import of the old per-window pane files (session/gui_state.h).
// Core code.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "workspace/error.h"
#include "workspace/fs.h"
#include "workspace/model.h"

namespace kt::ws {

inline constexpr int kSchemaVersion = 1;
inline constexpr std::string_view kStateFileName = "workspace.json";
inline constexpr std::size_t kMaxCorruptFiles = 5;
// The archive of earlier states: <state>/workspace-backups/workspace-<file_stamp>[-N].json.gz.
inline constexpr std::string_view kBackupDirName = "workspace-backups";
// A state file larger than this once unpacked is not a state file.
inline constexpr std::size_t kMaxStateFileSize = 64u << 20;

// "2026-11-20T09:15:02Z" (UTC, seconds) and back; and "20261120-091502" for file names and back.
std::string iso8601(std::int64_t unix_ms);
std::optional<std::int64_t> parse_iso8601(std::string_view text);
std::string file_stamp(std::int64_t unix_ms);
std::optional<std::int64_t> parse_file_stamp(std::string_view stamp);

struct WriterInfo {
    std::string app = "keepterm";
    std::string version;
    std::string build;
};

// What load validation fixed. Logged by the caller.
struct RepairLog {
    std::vector<std::string> notes;   // English, no terminal text
    bool any() const { return !notes.empty(); }
};

// The state file text (pretty, sorted keys, stable array order). `saved_unix_ms` < 0 omits
// "saved_at", which gives the content form used for the skip-identical compare.
std::string serialize_state(const StateSnapshot&, const WriterInfo&, std::int64_t saved_unix_ms);

// A migration step: rewrites a version-N document into version N+1.
struct Migration {
    int from = 0;
    std::function<bool(json::Value&)> apply;
};
// The steps of this build, in order (empty while only schema 1 exists).
std::span<const Migration> migrations();
// Applies the steps from `from` up to `to`. false when a step is missing or fails.
bool migrate(json::Value& doc, int from, int to, std::span<const Migration> steps);

struct ParseOutcome {
    StateSnapshot state;
    int file_schema = 0;
    bool newer_schema = false;   // loaded what this build understands; the caller goes read-only
    RepairLog repairs;
};

// Parse + migrate + validate + repair. Structural errors give StateCorrupt.
WsResult<ParseOutcome> parse_state(std::string_view text, IRandom& rng);

// Repairs in place (also used after building a state by hand): duplicate entity ids, duplicate
// session ids (first keeps it), dangling active_tab / focused / zoomed, windows on unknown
// projects, a missing scratch workspace, unsorted sidebar lists.
void repair_state(StateSnapshot& s, IRandom& rng, RepairLog& log);

// The default first-launch state: scratch with one tab (one pane in `home`), one window.
StateSnapshot default_state(IRandom& rng, std::string_view home);

// One pane of the old per-window files (<state>/windows/<session-id>.json).
struct LegacyPane {
    session::SessionId session;
    std::string cwd;
    std::string cwd_source;
    std::string title;
    std::uint64_t updated_unix_ms = 0;
};
// One scratch tab and one window per old pane, oldest first, the newest window key.
StateSnapshot state_from_legacy(std::span<const LegacyPane> panes, IRandom& rng, std::string_view home);

// ------------------------------------------------------------------------------ the store

enum class LoadStatus : std::uint8_t {
    Loaded,              // workspace.json loaded (maybe repaired)
    Empty,               // no file (or an empty one): default state
    ImportedLegacy,      // no file; the old per-window files were imported
    RestoredFromBackup,  // the file was corrupt, empty or gone; the newest backup that loads was loaded
    ResetAfterCorrupt,   // the file was corrupt and no backup loaded: default state
    NewerSchema,         // a newer build wrote it: loaded, read-only until "Save anyway"
    ReadOnlyIo,          // unreadable after 3 tries: default state, never saved this run
};
std::string_view to_string(LoadStatus);   // "loaded", "restored_from_backup", ... (CLI status)

struct LoadOutcome {
    StateSnapshot state;
    LoadStatus status = LoadStatus::Empty;
    bool read_only = false;
    int file_schema = 0;
    std::string corrupt_file;   // the renamed corrupt file, when any
    std::string restored_from;  // the backup loaded (RestoredFromBackup)
    std::string notice;         // English text for the GUI notice / banner; empty = none
    RepairLog repairs;
};

// One archived state, from its file name.
struct BackupInfo {
    std::string path;
    std::string name;
    std::int64_t saved_unix_ms = 0;
    int seq = 1;   // 2, 3, ... for more backups in the same second
};

// How long the archive keeps states. Age counts by the time in the name; the newest `keep_min`
// stay whatever their age, so a long pause or a clock jump never empties the archive.
// keep_ms 0: no archive (load() then archives nothing, nothing is pruned).
struct BackupPolicy {
    std::int64_t keep_ms = 14LL * 24 * 3600 * 1000;
    std::size_t keep_min = 10;
};

// The archive as a list to choose from (newest first in, newest first out): every state of the
// last `all_ms`, then the newest of each hour.
std::vector<BackupInfo> thin_backups(const std::vector<BackupInfo>& newest_first, std::int64_t now_unix_ms,
                                     std::int64_t all_ms = 24LL * 3600 * 1000);

// "3 projects, 7 tabs, 12 panes" of a state (English; the UI translates the words).
struct StateSummary {
    std::size_t projects = 0, tabs = 0, panes = 0;
};
StateSummary summarize(const StateSnapshot&);

// The state folder's files: load procedure, backup, corrupt handling, atomic writes.
//
// Backups: workspace.json.bak is the last file that loaded (written at load). The archive holds
// gzip copies of earlier states (write_backup; the scheduler decides when). A corrupt, empty or
// missing workspace.json is replaced by the newest of these that loads; only with none of them
// does the load fall back to the old per-window files or the default state.
class StateStore {
public:
    StateStore(IFileSystem& fs, IClock& clock, IRandom& rng, std::string state_dir);

    // The load procedure. `legacy` is asked for old panes when there is no state file.
    // `sleep_ms` waits between read retries (tests pass a no-op).
    LoadOutcome load(std::string_view home, const std::function<std::vector<LegacyPane>()>& legacy = {},
                     const std::function<void(int)>& sleep_ms = {});

    WsResult<void> write(std::string_view bytes);
    // "Save anyway" after NewerSchema: copies the file to workspace.json.v<N>-backup.
    WsResult<void> backup_newer(int file_schema);
    // Deletes workspace.json.tmp-* (and the archive's *.tmp-*) older than one minute (crash during a write).
    void clean_temp_files();

    // Archives `bytes` (a state file text) as a new gzip backup, then prunes. Returns its path; when
    // the newest backup holds the same bytes, that one's path, and nothing is written.
    // load() archives the file it loaded this way when the policy keeps any.
    WsResult<std::string> write_backup(std::string_view bytes);
    // Deletes the archived states the policy no longer keeps; returns how many went.
    std::size_t prune_backups();
    // The archive, newest first. Other files in the folder are ignored.
    std::vector<BackupInfo> backups();
    // The state text of an archived (gzip) or plain state file.
    WsResult<std::string> read_backup(const std::string& path);
    void set_backup_policy(BackupPolicy p) { policy_ = p; }
    const BackupPolicy& backup_policy() const { return policy_; }

    const std::string& dir() const { return dir_; }
    std::string file() const { return path_join(dir_, kStateFileName); }
    std::string backup_file() const { return file() + ".bak"; }
    std::string backup_dir() const { return path_join(dir_, kBackupDirName); }

private:
    std::string quarantine(const std::string& path);   // rename aside, prune to 5, returns new name
    std::string timestamp() const;
    // The newest backup (archive or .bak) that parses; false when none does.
    bool restore_newest(LoadOutcome& out);

    IFileSystem& fs_;
    IClock& clock_;
    IRandom& rng_;
    std::string dir_;
    BackupPolicy policy_;
};

}  // namespace kt::ws
