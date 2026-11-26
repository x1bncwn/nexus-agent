// VTParser: the Alt/meta decoding contract.
//
// Terminals send Alt+arrow in two shapes:
//   - the CSI form:   ESC [ 1 ; 3 A   (the modifier is IN the sequence)
//   - the meta form:  ESC ESC [ A     (a second ESC prefixes the sequence)
//
// The meta form must decode as EXACTLY ONE Alt+Up — a standalone Escape
// before it would cancel the running turn (or leave the focused lane)
// before the arrow ever arrives.
//
// The double-Esc interrupt must survive: "ESC ESC" (with no sequence) is
// TWO Escape events, one per flush — Esc, Esc kills a running turn.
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

/// Feed every byte through the parser; collect the events it produced.
static std::vector<Event> feed(VTParser& p, const std::string& bytes) {
  std::vector<Event> out;
  for (char c : bytes) {
    Event e = p.process(c);
    if (e.type != EventType::None) out.push_back(e);
  }
  return out;
}

int main() {
  // --- 1. The meta form: EXACTLY ONE Alt+Up, and no standalone Escape ------
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b[A");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 1065);
      CHECK(e[0].alt);
      CHECK(!e[0].ctrl);
      CHECK(!e[0].shift);
    }
  }

  // --- 2. The other meta arrows: B/C/D -> 1066/1067/1068, alt set --------
  {
    const int codes[3] = {1066, 1067, 1068};
    const char finals[3] = {'B', 'C', 'D'};
    for (int i = 0; i < 3; ++i) {
      VTParser p;
      auto e = feed(p, std::string("\x1b\x1b[") + finals[i]);
      CHECK(e.size() == 1);
      if (e.size() == 1) {
        CHECK(e[0].key == codes[i]);
        CHECK(e[0].alt);
      }
    }
  }

  // --- 3. The CSI form (unchanged): ESC [ 1;3A -> one Alt+Up --------------
  {
    VTParser p;
    auto e = feed(p, "\x1b[1;3A");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 1065);
      CHECK(e[0].alt);
      CHECK(!e[0].ctrl);
    }
  }

  // --- 4. A lone ESC flushes as the Escape key ----------------------------
  {
    VTParser p;
    auto e = feed(p, "\x1b");
    CHECK(e.empty());
    Event ev;
    CHECK(p.flushEscape(ev));
    CHECK(ev.type == EventType::Key);
    CHECK(ev.key == 27);
    CHECK(!ev.alt);
  }

  // --- 5. ESC ESC (no sequence): TWO Escapes, one per flush ----------------
  // (the double-Esc interrupt survives: Esc, Esc kills a running turn)
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b");
    CHECK(e.empty());
    Event ev1, ev2;
    CHECK(p.flushEscape(ev1));
    CHECK(ev1.key == 27);
    CHECK(!ev1.alt);
    CHECK(p.flushEscape(ev2));
    CHECK(ev2.key == 27);
    CHECK(!ev2.alt);
  }

  // --- 6. ESC x (the classic form, unchanged): Alt+x -----------------------
  {
    VTParser p;
    auto e = feed(p, "\x1bx");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 'x');
      CHECK(e[0].alt);
    }
  }

  // --- 6b. ESC ESC x (the design §5): the FIRST Escape is standalone, the
  // byte is parsed with the classic Alt+key semantics. So "ESC ESC x" is
  // Escape, then Alt+x — the pair is NOT a meta prefix when the byte that
  // follows does not start a sequence.
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1bx");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 27);  // the standalone Escape
      CHECK(!e[0].alt);
    }
    // The Alt+x follows (it is queued: the parser delivers one event per
    // call, and the reader's next call takes the queued one).
    Event ev;
    CHECK(p.flushEscape(ev));
    CHECK(ev.type == EventType::Key);
    CHECK(ev.key == 'x');
    CHECK(ev.alt);
  }

  // --- 7. A meta-prefixed MOUSE report keeps the user's Escape -------------
  // (upstream #8's scenario: the Escape must not be swallowed by the mouse)
  // The coordinates ride too: the SGR parser strips a fixed "ESC [ <"
  // prefix, so the meta form's buffer must be normalized (else x/y are
  // garbage).
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b[<0;1;1M");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Mouse);
      CHECK(e[0].x == 0);
      CHECK(e[0].y == 0);
    }
    Event ev;
    CHECK(p.flushEscape(ev));
    CHECK(ev.key == 27);
    CHECK(!ev.alt);
  }

  // --- 8. The PARAMETERIZED meta form (the buffer trap) -------------------
  // parseCSI strips exactly two bytes ("ESC ["); the meta form's buffer
  // holds TWO ESCs — so the buffer must be normalized before the parse or
  // the parameters are garbage and the key code is lost.
  // "ESC ESC [ 5 ~" must decode as Alt+PageUp (1001): without the
  // normalization the parameter field is garbage ("[5"), p1 falls back to
  // 1, and the key code is 0 (unknown) — the arrow would never arrive.
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b[5~");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 1001);
      CHECK(e[0].alt);
      CHECK(!e[0].ctrl);
    }
  }
  // The modifier-carrying form decodes the same way.
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b[1;3A");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 1065);
      CHECK(e[0].alt);
      CHECK(!e[0].ctrl);
    }
  }

  // --- 9. The meta form does NOT leak into the NEXT sequence ---------------
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b[A");
    auto e2 = feed(p, "\x1b[B");
    e.insert(e.end(), e2.begin(), e2.end());
    CHECK(e.size() == 2);
    if (e.size() == 2) {
      CHECK(e[0].key == 1065);
      CHECK(e[0].alt);
      CHECK(e[1].key == 1066);
      CHECK(!e[1].alt);
    }
  }

  // --- 10. The FRAGMENTED meta form: the flush lands between the two ESCs
  // and the sequence (the reader's 50ms grace period). The first Escape is
  // delivered (it was the user's own keypress); the sequence that follows
  // is PLAIN — but it must still DECODE (the key code must survive: the
  // parsers strip a fixed prefix length, so the buffer must be normalized
  // after the flush too).
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b");
    CHECK(e.empty());
    Event esc;
    CHECK(p.flushEscape(esc));
    CHECK(esc.key == 27);
    auto e2 = feed(p, "[5~");
    CHECK(e2.size() == 1);
    if (e2.size() == 1) {
      CHECK(e2[0].type == EventType::Key);
      CHECK(e2[0].key == 1001);  // PageUp
      CHECK(!e2[0].alt);
    }
  }

  // --- 11. THE CTRL+ALT COMBO (the 2026-11-26 live proof) ------------------
  //
  // A terminal sends alt+ctrl+<key> as ESC + the CONTROL byte (xterm's
  // "meta sends escape" convention — ctrl+alt+b is ESC 0x02). The Escape
  // state took the byte LITERALLY: the event carried the raw byte with
  // alt=true and ctrl=FALSE — so the app's {ctrl,alt} registrations never
  // matched and the advertised ctrl+alt scroll family (opencode's
  // session.line.up / session.page.up / …) was DEAD.
  {
    VTParser p;
    auto e = feed(p, "\x1b\x02");  // ESC + ctrl+b
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 'b');  // the LETTER, not the raw byte
      CHECK(e[0].ctrl);
      CHECK(e[0].alt);
      CHECK(!e[0].shift);
    }
  }
  // The "ESC ESC x" form (the design §5) decodes the same way: the first
  // Escape is standalone, the byte that follows is the ctrl+alt combo.
  {
    VTParser p;
    auto e = feed(p, "\x1b\x1b\x02");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 27);  // the standalone Escape
      CHECK(!e[0].alt);
    }
    Event ev;
    CHECK(p.flushEscape(ev));
    CHECK(ev.type == EventType::Key);
    CHECK(ev.key == 'b');
    CHECK(ev.ctrl);
    CHECK(ev.alt);
  }
  // The CONTROL bytes that are NOT letters keep their own meaning (the
  // same exclusion set the Start state uses): ESC + CR is alt+Enter, not
  // ctrl+M.
  {
    VTParser p;
    auto e = feed(p, "\x1b\r");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 13);
      CHECK(!e[0].ctrl);
      CHECK(e[0].alt);
    }
  }
  // A plain ESC + letter is UNCHANGED: alt+letter, no ctrl.
  {
    VTParser p;
    auto e = feed(p, "\x1b" "b");
    CHECK(e.size() == 1);
    if (e.size() == 1) {
      CHECK(e[0].type == EventType::Key);
      CHECK(e[0].key == 'b');
      CHECK(!e[0].ctrl);
      CHECK(e[0].alt);
    }
  }

  if (failures) std::printf("vt_parser_alt: %d failure(s)\n", failures);
  else std::printf("vt_parser_alt: OK\n");
  return failures ? 1 : 0;
}
