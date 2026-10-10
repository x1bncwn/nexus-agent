#ifndef NEXUS_TUI_REPLY_DUPE_TRACKER_H
#define NEXUS_TUI_REPLY_DUPE_TRACKER_H

/// Incremental verbatim re-emit suppression (2026-10-08 UI backstop,
/// rebuilt 2026-10-10 after the per-delta full-stream re-extraction
/// burned ~25% CPU in-turn: the old shape ran liveReplyText over the
/// WHOLE accumulated envelope on EVERY content delta — O(n²) over the
/// turn; a long streamed reply meant gigabytes of rescanning).
///
/// Contract:
///   - `onSettled(reply)` arms the tracker with the last settled reply
///     text of THIS turn (the expected duplicate). Empty disarms.
///   - `hold(rawDelta)` feeds the RAW streamed envelope bytes (deltas
///     may split arbitrarily — multibyte chars, escape sequences, and
///     the envelope prefix can straddle deltas). Returns true while
///     the decoded message text so far is a byte-prefix of the settled
///     reply (paint may be held); false permanently once the stream
///     diverges or outgrows it. Per-call work is O(new bytes) plus at
///     most one small rolling buffer — total O(stream).
///   - `holding()` — the last hold() result.
///   - `roundReset()` — clears decode state (round boundary; the
///     settled reply stays armed).
///   - Single-threaded (the UI feed lock covers all calls, as before).
///
/// Semantics parity with the old check: escaped forms (\n \t \r \" \\,
/// \uXXXX printable-ASCII) decode before comparison; non-printable
/// \uXXXX diverges (conservative — same limitation the old extractor
/// had: non-ASCII re-emits were never suppressed).

#include <cstddef>
#include <string>

namespace nexus {

class ReplyDupeTracker {
 public:
  void onSettled(const std::string& reply) {
    expected_ = reply;
    armed_ = !reply.empty();
    roundReset();
  }

  bool holding() const { return holding_; }

  /// Clear decode state for a new round (call when feed.content clears).
  void roundReset() {
    state_ = State::ScanPrefix;
    head_.clear();
    cand_.clear();
    esc_ = Esc::None;
    escHex_.clear();
    pendingUtf8_.clear();
    pendingUtf8Need_ = 0;
    diverged_ = !armed_;  // disarmed == never hold
    holding_ = false;
  }

  /// Feed raw streamed envelope bytes; true = hold painting (candidate
  /// still matches the settled reply prefix).
  bool hold(const std::string& rawDelta) {
    if (!armed_ || diverged_) {
      holding_ = false;
      return false;
    }
    for (const char c : rawDelta) step((unsigned char)c);
    holding_ = !diverged_;
    return holding_;
  }

 private:
  enum class State { ScanPrefix, ScanKeyTail, InMessage, Done };
  enum class Esc { None, Backslash, Unicode };

  void step(unsigned char c) {
    if (diverged_ || state_ == State::Done) return;

    if (state_ == State::ScanPrefix) {
      head_.push_back((char)c);
      if (head_.size() > kHeadCap) head_.erase(0, head_.size() - kHeadCap);
      // Key tolerance: "message": " with-or-without the space (the
      // streamed envelope uses a spaced colon; strict no-space matching
      // left the tracker in ScanPrefix and it held VACUOUSLY — everything
      // "matched" with zero decoding. Scan for the name, then the colon,
      // then any spaces, then the opening quote.
      const std::size_t at = head_.find(kMessageKey);
      if (at == std::string::npos) return;
      head_.erase(0, at + kMessageKeyLen);
      // Post-key separator (':' + spaces + opening quote) is consumed
      // by ScanKeyTail — a dedicated state, because after the erase the
      // key is no longer in head_ and find() can never re-match; the
      // separator bytes would otherwise pile up in ScanPrefix purgatory
      // (the live bug: head_=': "short', state never advanced).
      state_ = State::ScanKeyTail;
      for (const char h : head_) {
        step((unsigned char)h);
        if (diverged_ || state_ != State::ScanKeyTail) return;
      }
      head_.clear();
      return;
    }
    if (state_ == State::ScanKeyTail) {
      if (c == ' ' || c == ':' || c == '\t') return;
      if (c == '"') {
        state_ = State::InMessage;  // message text begins
        return;
      }
      diverge();  // unexpected shape — not our duplicate
      return;
      for (const char h : head_) {
        step((unsigned char)h);
        if (diverged_ || state_ == State::Done) return;
      }
      head_.clear();
      return;
    }

    // InMessage: pending multibyte assembly first.
    if (pendingUtf8Need_ > 0) {
      if ((c & 0xC0) != 0x80) {
        diverge();  // broken sequence — not our duplicate
        return;
      }
      pendingUtf8_.push_back((char)c);
      if (--pendingUtf8Need_ == 0) {
        for (const char m : pendingUtf8_) match((unsigned char)m);
        pendingUtf8_.clear();
      }
      return;
    }

    if (esc_ == Esc::Backslash) {
      esc_ = Esc::None;
      switch (c) {
        case 'n': match('\n'); return;
        case 't': match('\t'); return;
        case 'r': match('\r'); return;
        case '"': match('"'); return;
        case '\\': match('\\'); return;
        case 'u': esc_ = Esc::Unicode; escHex_.clear(); return;
        default: diverge(); return;
      }
    }
    if (esc_ == Esc::Unicode) {
      if (!isHex(c)) {
        diverge();
        return;
      }
      escHex_.push_back((char)c);
      if (escHex_.size() == 4) {
        esc_ = Esc::None;
        const unsigned v = hexVal(escHex_);
        if (v < 0x20 || v > 0x7E) {
          diverge();  // conservative, same as the old extractor
          return;
        }
        match((unsigned char)v);
      }
      return;
    }

    if (c == '\\') {
      esc_ = Esc::Backslash;
      return;
    }
    if (c == '"') {
      // Closing quote of the message: an exact-length duplicate?
      if (cand_.size() == expected_.size()) {
        state_ = State::Done;  // complete verbatim match; keep holding
      } else {
        diverge();  // shorter than the settled reply — new content
      }
      return;
    }
    if ((c & 0xF8) == 0xF0) {
      pendingUtf8Need_ = 3;
      pendingUtf8_ = std::string(1, (char)c);
      return;
    }
    if ((c & 0xF0) == 0xE0) {
      pendingUtf8Need_ = 2;
      pendingUtf8_ = std::string(1, (char)c);
      return;
    }
    if ((c & 0xE0) == 0xC0) {
      pendingUtf8Need_ = 1;
      pendingUtf8_ = std::string(1, (char)c);
      return;
    }
    match(c);
  }

  /// One decoded byte of candidate vs expected.
  void match(unsigned char c) {
    if (cand_.size() >= expected_.size()) {
      diverge();  // outgrew the settled reply (an exact dup can't)
      return;
    }
    if ((unsigned char)expected_[cand_.size()] != c) {
      diverge();
      return;
    }
    cand_.push_back((char)c);
  }

  void diverge() {
    diverged_ = true;
    holding_ = false;
  }

  static bool isHex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
  }
  static unsigned hexVal(const std::string& h) {
    unsigned v = 0;
    for (const char c : h) {
      v <<= 4;
      if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
      else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
      else v |= (unsigned)(c - 'A' + 10);
    }
    return v;
  }

  static constexpr const char* kMessageKey = "\"message\"";
  static constexpr std::size_t kMessageKeyLen = 9;  ///< |"message"|
  static constexpr std::size_t kHeadCap = 64;

  std::string expected_;   ///< the armed settled reply
  bool armed_ = false;
  bool diverged_ = false;  ///< permanent per-round
  bool holding_ = false;
  State state_ = State::ScanPrefix;
  std::string head_;       ///< rolling prefix-search buffer
  std::string cand_;       ///< decoded candidate (<= expected_.size())
  Esc esc_ = Esc::None;
  std::string escHex_;
  std::string pendingUtf8_;
  int pendingUtf8Need_ = 0;
};

}  // namespace nexus

#endif  // NEXUS_TUI_REPLY_DUPE_TRACKER_H
