// The deferral snapshot of a history series.
//
// Under a flood of output the history writer stores only the raw output and builds the text and
// the commands later, from the raw series, when the output calms down. Before the first raw
// record of a flood is stored, the store thread writes history/<id>/deferred.ktsn: the shadow
// terminal at the stream offset where the deferral starts, and the folder its commands run in.
// It is written after the text before that offset, so the store has every line up to it. While
// it exists, a recovery (session/history_catchup.h) takes the text from it and the store's raw
// series instead of from the checkpoint; once the text it covers is stored durably it is removed.
//
// The file: "KTDF", version (u32 = 1), from (u64), cwd length (u32), cwd, the KTSN snapshot of
// the shadow, CRC32C (u32) of everything before it. Little-endian.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "base/error.h"

namespace kt::session {

inline constexpr const char* kDeferralFile = "deferred.ktsn";

// The shadow terminal of the history writer and of a deferral's replay: kShadowRows of
// scrollback, fed at most kShadowPiece bytes between two collects. A byte adds at most one row
// (a resize pushes at most a screen more), so no row is evicted before the tap has read it.
inline constexpr uint32_t kShadowRows = 2048;
inline constexpr std::size_t kShadowPiece = 512;

struct Deferral {
    uint64_t from = 0;                // the stream offset the shadow had consumed up to
    std::string cwd;                  // the shell's last OSC 7 / 9;9 report then
    std::vector<std::byte> snapshot;  // KTSN of the shadow at `from`
};

std::vector<std::byte> encode_deferral(const Deferral& d);
// Errc::corrupt for anything but a whole file of this format.
Result<Deferral> decode_deferral(std::span<const std::byte> bytes);

// history/<id>/deferred.ktsn of a series folder.
inline std::filesystem::path deferral_path(const std::filesystem::path& series_dir) { return series_dir / kDeferralFile; }

}  // namespace kt::session
