#ifndef NEXUS_TUI_PROMPT_HISTORY_H
#define NEXUS_TUI_PROMPT_HISTORY_H

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace nexus {

/// The input line's PROMPT HISTORY — opencode's semantics
/// (`packages/tui/src/prompt/history.tsx:110-120`).
///
/// The model:
///   - the entries are the SUBMITTED prompts ✓ (the newest last ✓);
///   - the INDEX `0` is the DRAFT slot ✓ (the empty text ✓) and the
///     negative indices count from the NEWEST ✓ (`-1` = the newest ✓);
///   - `move` walks the history and returns the new text ✓ — or REFUSES
///     (`std::nullopt` ✓).
///
/// THE GUARD (opencode's ✓): when the current text differs from the
/// current slot's text and the text is non-empty, the move is REFUSED
/// ✓ — a pending draft is never overwritten ✓ (the operator's edit is
/// protected ✓).
///
/// THE REFUSAL THAT LETS THE PICKER OPEN ✓: from the draft slot the
/// forward move is ALWAYS refused ✓ (opencode's `next > 0` guard ✓) —
/// that is what lets the down arrow reach the subagent picker ✓.
///
/// The cap: 50 entries ✓ (opencode's `MAX_HISTORY_ENTRIES` ✓).
///
/// The seam is PURE ✓ — the app owns the wiring ✓ (the submit appends ✓,
/// the arrows recall ✓, the resume seeds ✓).
class PromptHistory {
 public:
  /// The maximum number of entries kept (opencode's cap).
  static constexpr std::size_t kMaxEntries = 50;

  /// Record a submitted prompt ✓.
  ///
  /// A duplicate of the LAST entry is not appended twice ✓ (opencode's
  /// `isDuplicateEntry` ✓ — it resets the index instead ✓). An empty
  /// text is ignored ✓ (an empty submit is not a prompt ✓).
  void append(const std::string& text) {
    if (text.empty()) return;
    if (!entries_.empty() && entries_.back() == text) {
      index_ = 0;  // the duplicate resets the walk ✓ (opencode ✓)
      return;
    }
    entries_.push_back(text);
    if (entries_.size() > kMaxEntries)
      entries_.erase(entries_.begin(),
                     entries_.begin() +
                         (entries_.size() - kMaxEntries));
    index_ = 0;  // the walk returns to the draft slot ✓
  }

  /// Walk the history: `-1` = older (the up arrow ✓), `+1` = newer (the
  /// down arrow ✓).
  ///
  /// @param direction `-1` or `+1` ✓.
  /// @param currentText the input line's current text ✓ (the guard's
  ///        input ✓).
  /// @return the recalled text ✓ (the empty string = the draft slot ✓)
  ///         or `std::nullopt` when the move is REFUSED ✓.
  std::optional<std::string> move(int direction, const std::string& currentText) {
    if (entries_.empty()) return std::nullopt;
    // THE GUARD ✓: a pending draft (a text that differs from the current
    // slot's text ✓) is never overwritten ✓.
    if (!currentText.empty() && currentText != slotText()) return std::nullopt;
    const int next = index_ + direction;
    // opencode's guard ✓: the draft slot is the newest end ✓ — a
    // forward move from it is always refused ✓ (the picker gets the key
    // ✓) and the walk never leaves the entries ✓.
    if (next > 0) return std::nullopt;
    if (next < -(int)entries_.size()) return std::nullopt;
    index_ = next;
    if (next == 0) return std::string();  // the draft slot ✓
    return entries_[entries_.size() + (std::size_t)next];
  }

  /// Return to the draft slot (the walk forgets its position ✓).
  void reset() { index_ = 0; }

  /// The number of entries (the draft slot is NOT an entry ✓).
  std::size_t size() const { return entries_.size(); }

 private:
  /// The current slot's text: the DRAFT slot is empty ✓ — every other
  /// slot is its entry ✓ (the negative index counts from the newest ✓).
  std::string slotText() const {
    if (index_ == 0) return std::string();
    const std::size_t i = entries_.size() + (std::size_t)index_;
    if (i >= entries_.size()) return std::string();
    return entries_[i];
  }

  std::vector<std::string> entries_;  ///< the submitted prompts (the oldest first)
  int index_ = 0;  ///< 0 = the draft slot; negative = from the newest
};

}  // namespace nexus

#endif  // NEXUS_TUI_PROMPT_HISTORY_H
