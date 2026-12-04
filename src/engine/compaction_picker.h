#ifndef MODERN_LEVELDB_ENGINE_COMPACTION_PICKER_H_
#define MODERN_LEVELDB_ENGINE_COMPACTION_PICKER_H_

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "format/internal_key.h"
#include "metadata/version.h"
#include "metadata/version_edit.h"

namespace modern_leveldb {

// Overlapping level-0 files amplify reads; this count triggers consolidation.
inline constexpr std::uint32_t Level0CompactionTrigger = 4;

// The level that most needs compaction and how much: at least 1 means that the
// level is full.
struct CompactionScore {
    std::uint32_t level;
    double score;
};

// A file whose seek budget ran out, in the version whose read found it.
struct SeekCompaction {
    std::uint32_t level;
    Version::File file;
};

// Parameters controlling level target byte budgets and dynamic level sizing.
struct CompactionPolicy {
    bool dynamic_level_bytes = false;
    std::uint64_t max_bytes_for_level_base = std::uint64_t{10} << 20U;
    double max_bytes_for_level_multiplier = 10.0;
};

// Effective level byte targets and L0 output base level for a Version.
struct LevelTargets {
    std::uint32_t base_level = 1;
    std::array<double, NumLevels> max_bytes{};
};

// A compaction of files of `level` with the files of `output_level` that
// overlap them. The version holds every file, so the files stay live.
struct Compaction {
    std::uint32_t level;
    std::shared_ptr<const Version> version;
    // The files of `level` and of `output_level`, each in its level's order.
    std::array<std::vector<Version::File>, 2> inputs;
    // The files of `output_level + 1` that overlap the inputs, in order.
    std::vector<Version::File> grandparents;
    // The largest internal key of the inputs of `level`, where the level's next
    // size compaction starts.
    InternalKey compact_pointer;
    // Destination level receiving outputs (level + 1 in static mode, or the
    // computed base_level when compacting from level 0 in dynamic mode).
    std::uint32_t output_level;
};

// Computes per-level byte targets and the L0 base output level. In static mode
// targets grow geometrically from L1; in dynamic mode targets scale backward
// from the bottommost level while never allowing L0 to jump over a non-empty
// shallower level.
[[nodiscard]] LevelTargets ComputeLevelTargets(const Version& version,
                                               const CompactionPolicy& policy = {});

// Scores pressure for levels with an output level. Level 0 uses file count;
// deeper levels use bytes relative to ComputeLevelTargets(version, policy).
// A score >= 1 is full, and ties choose the shallower level.
[[nodiscard]] CompactionScore ScoreCompaction(const Version& version,
                                              const CompactionPolicy& policy = {});

// Chooses size pressure first, otherwise a file with an exhausted seek budget,
// or nothing. A compact pointer rotates size-driven work through the level.
//
// Expands level-0 overlaps transitively and includes user-key boundary files
// plus next-level overlaps, preserving first-source read correctness. Extra
// source files are admitted only without new next-level inputs and below the
// 25-fold target-size work bound. See docs/learning/07-writes-and-compaction.md.
//
// Requires the version's comparator and compact pointers. Any seek candidate
// must be live at its stated level below NumLevels - 1. The target's 25-fold
// must fit in 64 bits.
[[nodiscard]] std::optional<Compaction> PickCompaction(
    std::shared_ptr<const Version> version, const InternalKeyComparator& comparator,
    std::span<const std::optional<InternalKey>, NumLevels> compact_pointers,
    const std::optional<SeekCompaction>& seek_compaction, std::uint64_t target_file_size,
    const CompactionPolicy& policy = {});

// Picks a manual range compaction at `level` overlapping [begin, end] (or
// (begin, end] when begin_exclusive is true), or nullopt if no file overlaps.
[[nodiscard]] std::optional<Compaction> PickRangeCompaction(
    std::shared_ptr<const Version> version, const InternalKeyComparator& comparator,
    std::uint32_t level, std::optional<ByteView> begin, std::optional<ByteView> end,
    std::uint64_t target_file_size, bool begin_exclusive = false,
    const CompactionPolicy& policy = {});

// Returns whether the compaction's one input can move to output_level
// unchanged: nothing in output_level overlaps it, and its grandparents total
// at most ten times the target file size.
[[nodiscard]] bool IsTrivialMove(const Compaction& compaction, std::uint64_t target_file_size);

// Returns an edit that records the compaction's pointer for its level and
// removes every input from level and output_level. A trivial move then adds
// its input to output_level, and a compaction adds its outputs there.
[[nodiscard]] VersionEdit CompactionEdit(const Compaction& compaction);

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_ENGINE_COMPACTION_PICKER_H_
