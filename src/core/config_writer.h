#ifndef NEXUS_CONFIG_WRITER_H
#define NEXUS_CONFIG_WRITER_H

/// The atomic-swap config writer (the config-interface pass, 2026-12-22 —
/// plans/2026-12-22-config-interface-pass-design.md).
///
/// ONE entry point owns every UI-driven `config.json` write. The file
/// carries LIVE API KEYS (gitignored for exactly that reason) and the
/// operator's hand-tuned structure — the writer preserves every member
/// (value AND order) and touches ONLY the caller's owned-key patches.
///
/// THE MECHANISM (the operator's "swap config", locked in the design):
///   1. read the current bytes (the backup basis); a MISSING file is an
///      ERROR, never a create;
///   2. write them verbatim to `<path>.bak` (the transient backup);
///   3. parse the ORIGINAL bytes (the typed-parse contract: a JSON OBJECT
///      or failure);
///   4. apply the patches (walk the member path; `remove=true` deletes);
///   5. serialize with the PrettyWriter (2-space indent);
///   6. write `<path>.new`, fsync, then `rename(.new → path)` — POSIX
///      rename is the ONE commit point: a reader sees either the old or
///      the new file, never a torn one;
///   7. delete the `.bak` on success. ANY failure restores the original
///      bytes and removes the temp files, then returns false with `err`
///      non-empty (the operator must never see a silent config loss).
///
/// THREAD CONTRACT: UI-thread-only (the single writer — the design's C3).
/// The agent worker never writes config. No locks: one thread, one file.
///
/// The patch path is member names inside the config object (an empty path
/// = the root is an error — a patch must name a member). A path that
/// traverses THROUGH a non-object (e.g. `inference.model.deep`, where
/// `model` is a string) is an apply FAILURE, not a silent skip.

#include <string>
#include <vector>

#include "rapidjson/document.h"

namespace nexus {

/// One owned-key patch: the key path inside the config object (each
/// element a member name) + the value to set. An empty `rapidjson::Value`
/// of type kNullType with `remove=true` REMOVES the key (the
/// persistence-shadow fix clears general-pool `model` keys through exactly
/// this).
struct ConfigPatch {
  std::vector<std::string> path;
  rapidjson::Value value;   ///< moved in; used only when `remove` is false
  bool remove = false;
};

/// Write `patches` into the JSON file at `path` (the mechanism above).
/// Returns true on success. On failure the ORIGINAL bytes are restored,
/// the temp files are gone, and `err` says why. `path` must exist.
bool saveConfigKeys(const std::string& path,
                     std::vector<ConfigPatch> patches, std::string& err);

}  // namespace nexus

#endif  // NEXUS_CONFIG_WRITER_H
