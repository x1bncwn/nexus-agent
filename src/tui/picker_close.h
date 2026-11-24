// The picker's close hook: the ONE-SHOT extraction.
//
// The 2026-11-23 picker segfault (the operator's live agent): the picker's
// close hook is a `std::function` MEMBER of the dialog, and closing the
// dialog can DESTROY it (the app's dialog stack holds the last reference).
// Reading the member AFTER the close is a use-after-free: the hook's
// closure is freed with the dialog, and the move-clone that follows copies
// the freed block's bytes (the allocator's freelist pointers) into the new
// closure — so the hook fires with GARBAGE captures and the app dies on
// the first dereference.
//
// The contract this file pins: the hook is TAKEN OUT FIRST, so the
// extracted hook owns its closure and stays valid no matter what the close
// does to the dialog.
#ifndef NEXUS_TUI_PICKER_CLOSE_H
#define NEXUS_TUI_PICKER_CLOSE_H

#include <functional>
#include <utility>

namespace nexus {

/// The picker's one-shot close hook (`std::function<void()>`).
using PickerCloseHook = std::function<void()>;

/// Take the picker's close hook OUT of its owner.
///
/// The owner's member is CLEARED (the hook fires exactly once) and the
/// returned hook is INDEPENDENT of the owner's lifetime — the caller may
/// destroy the owner (the dialog) before invoking it. That independence is
/// the whole point: the hook's closure must not die with the dialog.
///
/// @param on_close the owner's hook member (taken, never copied).
/// @return the extracted hook (empty when the member was empty).
inline PickerCloseHook takePickerCloseHook(PickerCloseHook& on_close) {
  if (!on_close) return PickerCloseHook();
  PickerCloseHook hook = std::move(on_close);
  on_close = nullptr;
  return hook;
}

}  // namespace nexus

#endif  // NEXUS_TUI_PICKER_CLOSE_H
