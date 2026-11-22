// VTParser: the READER contract.
//
// The parser unit (tests/test_vt_parser_alt.cpp) pins the Alt/meta
// DECODING. This file pins what the READER actually delivers — the
// production loop (Terminal::readRawEvent): the bytes are consumed in
// order, a call returns AT MOST ONE event, and when the bytes run out the
// 50 ms grace period expires and the parser is flushed ONCE.
//
// The three behaviors a person using this hits first:
//
//   1. A COMPLETED sequence owes NOTHING. A flush after "ESC [ A" (or
//      after a mouse report) must NOT deliver a phantom Escape: a stray
//      Escape cancels the running turn and leaves the focused lane — the
//      exact failure the Alt work was for.
//   2. The bracketed-paste mode SURVIVES the grace flush. The pasted
//      bytes must arrive as ONE Paste event, not as key events.
//   3. The Escape semantics of the approved design (§5): "ESC ESC x" is
//      Escape, then Alt+x; "ESC ESC" is TWO Escapes (the double-Esc
//      interrupt survives: Esc, Esc kills a running turn).
//
// Synthetic bytes only — no terminal.
#include <cstdio>
#include <string>
#include <vector>

#include "nexus_tui.hpp"

using nexustui::Event;
using nexustui::EventType;
using nexustui::VTParser;

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

/// The READER contract, emulated: one call consumes the available bytes
/// and returns AT MOST ONE event; when the bytes run out the grace period
/// expires and the parser is flushed ONCE (the production reader's
/// `flushEscape` at the end of its read loop).
class Reader {
 public:
  void feed(const std::string& bytes) { bytes_ += bytes; }

  /// One readRawEvent call. Returns false when nothing is pending (the
  /// production reader would block on the next poll).
  bool next(Event& ev) {
    while (pos_ < bytes_.size()) {
      ev = parser_.process(bytes_[pos_++]);
      if (ev.type != EventType::None) return true;
    }
    // The bytes ran out: the 50 ms grace expired -> ONE flush.
    if (parser_.flushEscape(ev)) return true;
    return false;
  }

  /// Drain every event the reader would deliver for the fed bytes.
  std::vector<Event> drain() {
    std::vector<Event> out;
    Event ev;
    while (next(ev)) out.push_back(ev);
    return out;
  }

 private:
  VTParser parser_;
  std::string bytes_;
  std::size_t pos_ = 0;
};

// --- 1. A completed sequence owes NOTHING ---------------------------------
static void test_a_completed_sequence_owes_no_escape() {
  Reader r;
  r.feed("\x1b[A");  // the plain Up arrow
  auto evs = r.drain();
  CHECK(evs.size() == 1);
  if (!evs.empty()) {
    CHECK(evs[0].type == EventType::Key);
    CHECK(evs[0].key == 1065);  // Up
    CHECK(!evs[0].alt);
  }
}

static void test_a_mouse_report_owes_no_escape() {
  Reader r;
  r.feed("\x1b[<0;1;1M");  // an SGR left-button press at (0,0)
  auto evs = r.drain();
  CHECK(evs.size() == 1);
  if (!evs.empty()) {
    CHECK(evs[0].type == EventType::Mouse);
    CHECK(evs[0].x == 0);
    CHECK(evs[0].y == 0);
  }
}

// --- 2. The bracketed paste survives the grace flush ----------------------
static void test_the_bracketed_paste_survives_the_grace_flush() {
  Reader r;
  r.feed("\x1b[200~");  // the paste START
  // The start produces no event of its own, and the grace flush must not
  // deliver an Escape (nor leave the paste mode).
  {
    Event ev;
    CHECK(!r.next(ev));
  }
  // The body arrives LATER (the 50 ms grace expired in between): it must
  // be collected as ONE Paste event, not delivered as key events.
  r.feed("hello\x1b[201~");
  auto evs = r.drain();
  CHECK(evs.size() == 1);
  if (!evs.empty()) {
    CHECK(evs[0].type == EventType::Paste);
    CHECK(evs[0].paste_text == "hello");
  }
}

// --- 3. The design's Escape semantics -------------------------------------
static void test_esc_esc_x_is_escape_then_alt_x() {
  Reader r;
  r.feed("\x1b\x1bx");
  auto evs = r.drain();
  CHECK(evs.size() == 2);
  if (evs.size() == 2) {
    CHECK(evs[0].type == EventType::Key);
    CHECK(evs[0].key == 27);  // the standalone Escape
    CHECK(!evs[0].alt);
    CHECK(evs[1].type == EventType::Key);
    CHECK(evs[1].key == 'x');  // then the classic Alt+x
    CHECK(evs[1].alt);
  }
}

static void test_esc_esc_is_two_escapes() {
  Reader r;
  r.feed("\x1b\x1b");
  auto evs = r.drain();
  CHECK(evs.size() == 2);
  for (const auto& e : evs) {
    CHECK(e.type == EventType::Key);
    CHECK(e.key == 27);
    CHECK(!e.alt);
  }
}

// --- 4. The Alt decoding survives the rework ------------------------------
static void test_the_meta_prefix_is_still_exactly_one_alt_key() {
  Reader r;
  r.feed("\x1b\x1b[A");
  auto evs = r.drain();
  CHECK(evs.size() == 1);
  if (!evs.empty()) {
    CHECK(evs[0].type == EventType::Key);
    CHECK(evs[0].key == 1065);
    CHECK(evs[0].alt);
  }
}

static void test_the_meta_mouse_report_keeps_the_users_escape() {
  Reader r;
  r.feed("\x1b\x1b[<0;1;1M");
  auto evs = r.drain();
  CHECK(evs.size() == 2);  // the mouse report + the user's own Escape
  if (evs.size() == 2) {
    CHECK(evs[0].type == EventType::Mouse);
    CHECK(evs[0].x == 0);
    CHECK(evs[0].y == 0);
    CHECK(evs[1].type == EventType::Key);
    CHECK(evs[1].key == 27);
    CHECK(!evs[1].alt);
  }
}

int main() {
  test_a_completed_sequence_owes_no_escape();
  test_a_mouse_report_owes_no_escape();
  test_the_bracketed_paste_survives_the_grace_flush();
  test_esc_esc_x_is_escape_then_alt_x();
  test_esc_esc_is_two_escapes();
  test_the_meta_prefix_is_still_exactly_one_alt_key();
  test_the_meta_mouse_report_keeps_the_users_escape();

  if (failures) std::printf("vt_parser_reader: %d failure(s)\n", failures);
  else std::printf("vt_parser_reader: OK\n");
  return failures ? 1 : 0;
}
