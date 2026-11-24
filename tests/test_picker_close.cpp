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
#include <cstdio>
#include <functional>
#include <memory>

#include "tui/picker_close.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

/// The stand-in for the dialog that owns the hook member.
struct FakeDialog {
  nexus::PickerCloseHook on_close;
};

int main() {
  // --- the EMPTY member: the extracted hook is empty (no crash) ---------
  {
    nexus::PickerCloseHook member;
    nexus::PickerCloseHook hook = nexus::takePickerCloseHook(member);
    CHECK(!hook);
  }

  // --- the ONE-SHOT: taking empties the member --------------------------
  {
    int fired = 0;
    nexus::PickerCloseHook member = [&fired]() { ++fired; };
    nexus::PickerCloseHook hook = nexus::takePickerCloseHook(member);
    CHECK(static_cast<bool>(member) == false);
    CHECK(static_cast<bool>(hook) == true);
    hook();
    CHECK(fired == 1);
    // A second take finds nothing (the hook fires once).
    nexus::PickerCloseHook again = nexus::takePickerCloseHook(member);
    CHECK(!again);
  }

  // --- THE REGRESSION PIN: the extracted hook OUTLIVES its owner --------
  // The owner (the dialog) dies BEFORE the hook fires — exactly what
  // `PickerDialog::dismiss()` does (close() destroys the dialog). The
  // extracted hook must still fire, with its captures intact: the broken
  // order (read the member after the owner died) fires a hook whose
  // closure was freed with the owner.
  {
    int fired = 0;
    auto owner = std::make_unique<FakeDialog>();
    owner->on_close = [&fired]() { ++fired; };
    nexus::PickerCloseHook hook = nexus::takePickerCloseHook(owner->on_close);
    owner.reset();  // the dialog dies — its member's closure is freed
    CHECK(static_cast<bool>(hook) == true);
    hook();         // must still fire — the captures are intact
    CHECK(fired == 1);
  }

  // --- the hook fires ONCE even if the owner dies and the hook is taken
  //     twice from two members --------------------------------------------
  {
    int fired = 0;
    FakeDialog owner;
    owner.on_close = [&fired]() { ++fired; };
    nexus::PickerCloseHook hook = nexus::takePickerCloseHook(owner.on_close);
    nexus::PickerCloseHook second = nexus::takePickerCloseHook(owner.on_close);
    hook();
    CHECK(fired == 1);
    CHECK(!second);
  }

  if (failures == 0) std::printf("picker_close: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}
