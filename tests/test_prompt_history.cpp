// PromptHistory: the input line's prompt history — opencode's semantics
// (packages/tui/src/prompt/history.tsx:110-120).
//
// The history is PURE (no terminal, no widget): the app owns the wiring
// (the submit appends, the arrows recall) and this seam owns the
// semantics — the draft slot, the guard that protects a pending draft,
// and the refusal that lets the down arrow reach the picker.
//
// The assertions are on the VALUES (the recalled text ✓) and on the
// refusal (std::nullopt ✓) — never on prose.
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "tui/prompt_history.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::PromptHistory;

int main() {
  // --- the empty history refuses every move (there is nothing to recall).
  {
    PromptHistory h;
    CHECK(h.size() == 0);
    CHECK(!h.move(-1, "").has_value());
    CHECK(!h.move(1, "").has_value());
  }

  // --- the walk: the newest first, the draft slot last.
  {
    PromptHistory h;
    h.append("a");
    h.append("b");
    CHECK(h.size() == 2);
    // Up from the draft slot -> the newest entry.
    auto newest = h.move(-1, "");
    CHECK(newest.has_value());
    CHECK(newest.value_or("x") == "b");
    // Up again -> the older entry.
    auto older = h.move(-1, "b");
    CHECK(older.has_value());
    CHECK(older.value_or("x") == "a");
    // Down -> back to the newer entry.
    auto newer = h.move(1, "a");
    CHECK(newer.has_value());
    CHECK(newer.value_or("x") == "b");
    // Down -> the DRAFT slot (the empty text).
    auto draft = h.move(1, "b");
    CHECK(draft.has_value());
    CHECK(draft.value_or("x") == "");
    // Down from the draft slot -> REFUSED (opencode's `next > 0` guard —
    // this is what lets the down arrow reach the picker).
    CHECK(!h.move(1, "").has_value());
  }

  // --- the DRAFT GUARD: a pending draft is never overwritten.
  {
    PromptHistory h;
    h.append("a");
    h.append("b");
    // The draft differs from the current slot's text and is non-empty.
    CHECK(!h.move(-1, "a pending draft").has_value());
    // The same text as the current slot's text -> allowed.
    auto ok = h.move(-1, "");
    CHECK(ok.has_value());
    CHECK(ok.value_or("x") == "b");
    // From the recalled slot, a different draft is refused too.
    CHECK(!h.move(-1, "another draft").has_value());
    // The empty text is always allowed (it matches the draft slot).
    auto again = h.move(-1, "");
    CHECK(again.has_value());
    CHECK(again.value_or("x") == "a");
  }

  // --- the draft slot's text is EMPTY: a non-empty draft is refused
  //     from the draft slot even when it equals the oldest entry.
  {
    PromptHistory h;
    h.append("a");
    h.append("b");
    CHECK(!h.move(-1, "a").has_value());  // "a" is the oldest entry
    CHECK(!h.move(-1, "anything").has_value());
  }

  // --- a duplicate of the last entry is NOT appended twice; the index
  //     resets to the draft slot.
  {
    PromptHistory h;
    h.append("a");
    h.append("b");
    h.append("b");
    CHECK(h.size() == 2);
    // The index was reset by the duplicate append -> the walk starts at
    // the newest entry again.
    auto newest = h.move(-1, "");
    CHECK(newest.has_value());
    CHECK(newest.value_or("x") == "b");
  }

  // --- reset() returns to the draft slot.
  {
    PromptHistory h;
    h.append("a");
    h.append("b");
    auto newest = h.move(-1, "");
    CHECK(newest.has_value());
    h.reset();
    // From the draft slot the next move is refused (the guard) and the
    // walk starts at the newest entry.
    CHECK(!h.move(1, "").has_value());
    auto again = h.move(-1, "");
    CHECK(again.has_value());
    CHECK(again.value_or("x") == "b");
  }

  // --- the cap: the newest 50 entries survive.
  {
    PromptHistory h;
    for (int i = 0; i < 60; ++i) h.append("entry " + std::to_string(i));
    CHECK(h.size() == 50);
    auto newest = h.move(-1, "");
    CHECK(newest.has_value());
    CHECK(newest.value_or("x") == "entry 59");
    // The oldest survivors: 50 entries -> the 50th walk back is "entry 10".
    std::string text = newest.value_or("");
    for (int i = 0; i < 49; ++i) {
      auto next = h.move(-1, text);
      CHECK(next.has_value());
      text = next.value_or("");
    }
    CHECK(text == "entry 10");
  }

  // --- an empty append is ignored (an empty submit is not a prompt).
  {
    PromptHistory h;
    h.append("");
    CHECK(h.size() == 0);
    h.append("a");
    CHECK(h.size() == 1);
  }

  if (failures) std::printf("prompt_history: %d failure(s)\n", failures);
  else std::printf("prompt_history: OK\n");
  return failures ? 1 : 0;
}
