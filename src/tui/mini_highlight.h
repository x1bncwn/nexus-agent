#ifndef NEXUS_TUI_MINI_HIGHLIGHT_H
#define NEXUS_TUI_MINI_HIGHLIGHT_H

// Miniature syntax/markdown renderer for the TUI, modeled on opencode's
// visual spec (packages/tui + OpenTUI's code/diff viewers): per-language
// keyword/string/comment/number tokenizing (a pragmatic stand-in for
// tree-sitter — highlightCode()/renderMarkdown() are the seam to swap in
// real grammars later without touching callers), opencode's dark palette,
// and "subtle" mode (every fg mixed toward a base color — opencode's
// thinkingOpacity for reasoning bodies).
//
// ADDING A LANGUAGE is data, not code: registerLanguage("gleam", {
//   .keywords = {...}, .lineComment = "//", .blockComments = true })
// — plus optionally an alias entry via registerAlias("gleam", "gm").
// Built-ins (cpp, js, python, bash, go, rust, java, json, yaml, make,
// cmake, toml, diff, markdown) register the same way at static init.
//
// Pure logic: no I/O, no widgets; output is a StyledText of colored spans.
// Tested by tests/test_mini_highlight.cpp.

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include <nexus_tui.hpp>

namespace nexus {

// nexustui types used throughout this header.
using nexustui::Color;
using nexustui::StyledText;
using nexustui::TextSpan;

struct MiniTheme {
  // opencode dark syntax palette.
  Color comment{128, 128, 128};    // #808080
  Color keyword{157, 124, 216};   // #9d7cd8
  Color function{250, 178, 131};   // #fab283
  Color variable{224, 108, 117};   // #e06c75
  Color string{127, 216, 143};    // #7fd88f
  Color number{245, 167, 66};     // #f5a742
  Color type{229, 192, 123};      // #e5c07b
  Color op{86, 182, 194};          // #56b6c2
  Color punct{238, 238, 238};      // #eeeeee
  // Markdown roles.
  Color mdHeading{157, 124, 216};  // #9d7cd8
  Color mdLink{250, 178, 131};     // #fab283
  Color mdCode{127, 216, 143};    // #7fd88f
  Color mdQuote{229, 192, 123};    // #e5c07b
  Color mdStrong{245, 167, 66};   // #f5a742
  // Diff roles (sign + line tinting; backgrounds stay the Paragraph's).
  Color diffAdd{184, 219, 135};    // #b8db87
  Color diffDel{226, 106, 117};    // #e26a75
  Color diffMuted{143, 143, 143};  // #8f8f8f
};

namespace mini_detail {

// ---- language registry (data-driven; extend via registerLanguage) -------
struct LangSpec {
  std::unordered_set<std::string> keywords;
  std::string lineComment;       // "" = no line comments
  bool blockComments = false;    // /* */ (c-family)
  std::string extraStringQuotes; // e.g. "`" for js
};

// The registry: alias→canonical + canonical→spec. Mutex-guarded so future
// call sites can register from anywhere (realistically: static init).
inline std::mutex& regMutex() {
  static std::mutex m;
  return m;
}
inline std::map<std::string, LangSpec>& registry() {
  static std::map<std::string, LangSpec> r = [] {
    std::map<std::string, LangSpec> r;
    auto add = [&r](const char* name, std::initializer_list<const char*> kws,
                    const char* lineComment, bool block = false,
                    const char* extraQuotes = "") {
      LangSpec s;
      for (const char* k : kws) s.keywords.insert(k);
      s.lineComment = lineComment;
      s.blockComments = block;
      s.extraStringQuotes = extraQuotes;
      r[name] = std::move(s);
    };
    add("cpp",
        {"alignas", "auto", "bool", "break", "case", "catch", "char",
         "class", "const", "constexpr", "continue", "default", "delete",
         "do", "double", "else", "enum", "explicit", "extern", "false",
         "float", "for", "friend", "goto", "if", "inline", "int", "long",
         "mutable", "namespace", "new", "noexcept", "nullptr", "operator",
         "private", "protected", "public", "return", "short", "signed",
         "sizeof", "static", "struct", "switch", "template", "this",
         "throw", "true", "try", "typedef", "typename", "union",
         "unsigned", "using", "virtual", "void", "volatile", "while"},
        "//", true);
    add("js",
        {"async", "await", "break", "case", "catch", "class", "const",
         "continue", "default", "delete", "do", "else", "export",
         "extends", "false", "finally", "for", "function", "if", "import",
         "in", "instanceof", "let", "new", "null", "of", "return", "super",
         "switch", "this", "throw", "true", "try", "typeof", "undefined",
         "var", "void", "while", "yield"},
        "//", true, "`");
    add("python",
        {"and", "as", "assert", "async", "await", "break", "class",
         "continue", "def", "del", "elif", "else", "except", "False",
         "finally", "for", "from", "global", "if", "import", "in", "is",
         "lambda", "None", "not", "or", "pass", "raise", "return", "True",
         "try", "while", "with", "yield"},
        "#");
    add("bash",
        {"case", "do", "done", "elif", "else", "esac", "fi", "for",
         "function", "if", "in", "return", "then", "until", "while"},
        "#");
    add("go",
        {"break", "case", "chan", "const", "continue", "default", "defer",
         "else", "fallthrough", "for", "func", "go", "goto", "if",
         "import", "interface", "map", "package", "range", "return",
         "select", "struct", "switch", "type", "var"},
        "//", true);
    add("rust",
        {"as", "async", "await", "break", "const", "continue", "crate",
         "dyn", "else", "enum", "extern", "false", "fn", "for", "if",
         "impl", "in", "let", "loop", "match", "mod", "move", "mut", "pub",
         "ref", "return", "self", "static", "struct", "super", "trait",
         "true", "type", "unsafe", "use", "where", "while"},
        "//", true);
    add("java",
        {"abstract", "boolean", "break", "byte", "case", "catch", "char",
         "class", "const", "continue", "default", "do", "double", "else",
         "enum", "extends", "final", "finally", "float", "for", "if",
         "implements", "import", "instanceof", "int", "interface", "long",
         "native", "new", "package", "private", "protected", "public",
         "return", "short", "static", "super", "switch", "synchronized",
         "this", "throw", "throws", "try", "void", "volatile", "while",
         "true", "false", "null"},
        "//", true);
    // Comment-only families (make/cmake/toml): keywords minimal, '#' lines.
    add("make", {"ifeq", "endif", "include", "export"}, "#");
    add("cmake", {"if", "else", "endif", "function", "endfunction", "set",
                  "target_link_libraries", "add_executable", "add_library",
                  "include_directories", "find_package", "project"},
        "#");
    add("toml", {}, "#");
    return r;
  }();
  return r;
}
inline std::map<std::string, std::string>& aliases() {
  static std::map<std::string, std::string> a = [] {
    std::map<std::string, std::string> m = {
        {"c", "cpp"}, {"h", "cpp"}, {"cc", "cpp"}, {"cxx", "cpp"},
        {"hpp", "cpp"}, {"c++", "cpp"}, {"cpp", "cpp"},
        {"js", "js"}, {"jsx", "js"}, {"ts", "js"}, {"tsx", "js"},
        {"javascript", "js"}, {"typescript", "js"},
        {"py", "python"}, {"python", "python"},
        {"sh", "bash"}, {"zsh", "bash"}, {"shell", "bash"},
        {"console", "bash"}, {"bash", "bash"},
        {"json", "json"},
        {"yaml", "yaml"}, {"yml", "yaml"},
        {"go", "go"}, {"rs", "rust"}, {"rust", "rust"},
        {"java", "java"}, {"kt", "java"},
        {"makefile", "make"}, {"make", "make"}, {"cmake", "cmake"},
        {"diff", "diff"}, {"patch", "diff"}, {"udiff", "diff"},
        {"md", "markdown"}, {"markdown", "markdown"},
        {"toml", "toml"}, {"ini", "toml"},
    };
    return m;
  }();
  return a;
}

}  // namespace mini_detail

// Register a NEW language (or replace a built-in). Canonical name + spec;
// call registerAlias() for extension/fence aliases. Thread-safe.
inline void registerLanguage(const std::string& canonical,
                             mini_detail::LangSpec spec) {
  std::lock_guard<std::mutex> lk(mini_detail::regMutex());
  mini_detail::registry()[canonical] = std::move(spec);
  mini_detail::aliases()[canonical] = canonical;
}
inline void registerAlias(const std::string& alias,
                          const std::string& canonical) {
  std::lock_guard<std::mutex> lk(mini_detail::regMutex());
  mini_detail::aliases()[alias] = canonical;
}

namespace mini_detail {

inline std::string lower(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

// Fence-language / extension → canonical name. "" = unknown → plain.
inline std::string canonLang(const std::string& in) {
  std::string s = lower(in);
  auto dot = s.rfind('.');
  if (dot != std::string::npos && dot + 1 < s.size()) s = s.substr(dot + 1);
  std::lock_guard<std::mutex> lk(regMutex());
  auto it = aliases().find(s);
  return it == aliases().end() ? std::string() : it->second;
}

inline const LangSpec* specFor(const std::string& canon) {
  if (canon.empty()) return nullptr;
  std::lock_guard<std::mutex> lk(regMutex());
  auto it = registry().find(canon);
  return it == registry().end() ? nullptr : &it->second;
}

inline bool isIdentChar(char c) {
  return std::isalnum((unsigned char)c) || c == '_' || c == '$';
}

inline Color mix(const Color& fg, const Color& base, double alpha) {
  auto ch = [&](int f, int b) {
    return (unsigned char)(f * alpha + b * (1.0 - alpha));
  };
  return Color(ch(fg.r, base.r), ch(fg.g, base.g), ch(fg.b, base.b));
}

// Span builder: everything public (internal detail); batches runs so the
// StyledText stays compact.
struct SpanBuilder {
  MiniTheme th_;
  const Color* base_ = nullptr;
  double alpha_ = 1.0;
  StyledText out_;

  SpanBuilder(const MiniTheme& t, const Color* base, double alpha)
      : th_(t), base_(base), alpha_(alpha) {}
  Color c(const Color& role) const {
    return (base_ && alpha_ < 1.0) ? mix(role, *base_, alpha_) : role;
  }
  void push(const std::string& text, const Color& role) {
    if (!text.empty()) out_.colored(text, c(role));
  }
  void plain(const std::string& text) {
    if (!text.empty()) out_.add(text);
  }
  StyledText take() { return std::move(out_); }
};

/// Split `line` into chunks of at most `w` CELLS each ✓ (w ≤ 0 → one
/// chunk, no wrap ✓). Cuts land on codepoint boundaries ✓; a codepoint
/// wider than the column rides its own chunk ✓ (it is never split ✓).
/// The measurement is the vendored DISPLAY width ✓ — the same cell rule
/// the widget's own wrap uses ✓.
inline std::vector<std::string> chunkByCells(const std::string& line, int w) {
  std::vector<std::string> out;
  if (w <= 0) {
    out.push_back(line);
    return out;
  }
  std::string cur;
  int col = 0;
  std::size_t i = 0;
  while (i < line.size()) {
    const int len = nexustui::utf8_char_byte_length(line, i);
    const int cw = nexustui::utf8_display_width(line.substr(i, len));
    if (col + cw > w && !cur.empty()) {
      out.push_back(std::move(cur));
      cur.clear();
      col = 0;
    }
    cur.append(line, i, len);
    col += cw;
    i += len;
  }
  out.push_back(std::move(cur));
  return out;
}

// ---- diff --------------------------------------------------------------
// THE NUMBERED DIFF BLOCK (the 2026-12-28 opencode parity — the
// operator's "implement all"): every content line carries its FILE LINE
// NUMBER ✓ (the @@ header seeds the counters ✓; context shows the shared
// number ✓, '-' the OLD file's ✓, '+' the NEW file's ✓), and the whole
// block rides a LEFT BORDER ✓ (the BlockTool shape ✓). WIDTH > 120 →
// SPLIT VIEW ✓ (opencode's auto rule ✓): each del/ins run pairs across
// the divider — OLD left, NEW right ✓ — each half numbered ✓; a half
// longer than its column truncates with "…" (the unified view carries
// the full line ✓). Header/hunk/context lines span the width ✓.
// width <= 120 (or 0) → unified ✓ — the default for every caller that
// predates the seam ✓.
inline StyledText highlightDiff(const std::string& text, SpanBuilder& sb,
                                int width = 0) {
  enum Kind { KHeader, KHunk, KDel, KIns, KCtx, KOther };
  struct Row {
    Kind kind = KOther;
    std::string line;  ///< the RAW line ✓ (the sign rides with it ✓)
    int num = 0;       ///< the displayed number (0 = none ✓)
  };
  // The hunk-header number parse: the FIRST integer after the marker ✓
  // — the comma that follows it separates the START from the COUNT
  // ("@@ -1,3" seeds line 1, not 13 ✓), so any non-digit ENDS the
  // number ✓; 0 = absent ✓ (the counters keep their course ✓).
  auto hunkNumber = [](const std::string& l, char marker) {
    const std::size_t p = l.find(marker);
    if (p == std::string::npos) return 0;
    int v = 0;
    bool any = false;
    for (std::size_t i = p + 1; i < l.size(); ++i) {
      const char c = l[i];
      if (c >= '0' && c <= '9') {
        v = v * 10 + (c - '0');
        any = true;
      } else {
        break;  // the "," (or a space / anything) ends it ✓
      }
    }
    return any ? v : 0;
  };
  // The file headers ("--- a/x" / "+++ b/x") are NOT del/ins lines ✓ —
  // they carry no number ✓ (a bare "-" line IS a deletion ✓).
  auto isFileHeader = [](const std::string& l) {
    return l == "---" || l.rfind("--- ", 0) == 0 || l == "+++" ||
           l.rfind("+++ ", 0) == 0;
  };
  auto digitsOf = [](int v) {
    int d = 1;
    for (; v >= 10; v /= 10) ++d;
    return d;
  };

  std::vector<Row> rows;
  int oldNo = 1, newNo = 1, maxDigits = 1;
  {
    std::string line;
    std::istringstream is(text);
    while (std::getline(is, line)) {
      Row r;
      r.line = line;
      if (line.rfind("@@", 0) == 0) {
        r.kind = KHunk;
        const int o = hunkNumber(line, '-');
        const int n = hunkNumber(line, '+');
        if (o > 0) oldNo = o;
        if (n > 0) newNo = n;
      } else if (isFileHeader(line)) {
        r.kind = KHeader;
      } else if (!line.empty() && line[0] == '-') {
        r.kind = KDel;
        r.num = oldNo++;
      } else if (!line.empty() && line[0] == '+') {
        r.kind = KIns;
        r.num = newNo++;
      } else if (!line.empty() && line[0] == '=') {
        r.kind = KOther;
      } else {
        r.kind = KCtx;
        r.num = oldNo;
        ++oldNo;
        ++newNo;
      }
      if (r.num > maxDigits) maxDigits = digitsOf(r.num);
      rows.push_back(std::move(r));
    }
  }

  const bool split = width > 120;
  // The column geometry ✓: the result row's gutter is 5 cells ✓ and the
  // border "┃ " takes 2 ✓; the split subtracts the divider cell and
  // halves what remains (the odd cell goes to the LEFT ✓).
  const int avail = width - 7;
  const int halfL = split && avail > 3 ? avail / 2 : 0;
  const int halfR = split && avail > 3 ? avail - 1 - halfL : 0;
  auto numField = [&](int num) {
    std::string s = std::to_string(num);
    if ((int)s.size() < maxDigits)
      s = std::string(maxDigits - (int)s.size(), ' ') + s;
    return s;
  };
  // Fit to EXACTLY w CELLS ✓ — over-length truncates with "…" (the
  // marker is one CELL ✓ — the narrow-glyph patch ✓; it rides as a
  // UTF-8 string ✓ — a char literal cannot hold it ✓). The cut lands on a
  // codepoint boundary ✓ (a multi-byte codepoint is never split ✓); the
  // padding is cell-based ✓ (the divider's column stays fixed with
  // multi-byte content ✓).
  auto fit = [](std::string s, int w) {
    if (w <= 0) return std::string();
    const int dw = nexustui::utf8_display_width(s);
    if (dw > w) {
      if (w == 1) return std::string("…");
      int col = 0;
      std::size_t cut = 0;
      while (cut < s.size()) {
        const int len = nexustui::utf8_char_byte_length(s, cut);
        const int cw = nexustui::utf8_display_width(s.substr(cut, len));
        if (col + cw > w - 1) break;
        col += cw;
        cut += len;
      }
      return s.substr(0, cut) + "…";
    }
    if (dw < w) s.append(w - dw, ' ');
    return s;
  };
  auto roleOf = [&](Kind k) -> const Color& {
    if (k == KIns) return sb.th_.diffAdd;
    if (k == KDel) return sb.th_.diffDel;
    return sb.th_.diffMuted;
  };
  bool first = true;
  auto newline = [&]() {
    if (!first) sb.plain("\n");
    first = false;
  };
  const std::string border = "┃ ";

  if (!split) {
    // UNIFIED ✓ — one row per line: border + number + the line's content
    // ✓ (the content keeps its role color ✓ — the sign rides with it ✓).
    // A line longer than the width WRAPS ✓: the continuation rows carry
    // the gutter's indent ✓ (the wrapped body stays under the border's
    // column ✓ — the fragments never escape the gutter ✓). width ≤ 0
    // (unknown) → no wrap ✓.
    for (const Row& r : rows) {
      const bool numbered = r.num > 0;
      const int gutterCells = 2 + (numbered ? maxDigits + 1 : 0);
      const int contentW = width > 0 ? width - gutterCells : 0;
      const std::vector<std::string> chunks = chunkByCells(r.line, contentW);
      for (std::size_t ci = 0; ci < chunks.size(); ++ci) {
        newline();
        if (ci == 0) {
          sb.push(border, sb.th_.diffMuted);
          if (numbered) sb.push(numField(r.num) + " ", sb.th_.diffMuted);
        } else {
          sb.push(std::string(gutterCells, ' '), sb.th_.diffMuted);
        }
        sb.push(chunks[ci], roleOf(r.kind));
      }
    }
    return sb.take();
  }

  // SPLIT ✓ — headers/hunks/context span the width ✓; del/ins runs pair
  // across the divider ✓ (OLD left ✓, NEW right ✓ — the halves pad to
  // their columns so the divider sits at a FIXED column ✓).
  const int colL = halfL - maxDigits - 1;  // the content columns ✓
  const int colR = halfR - maxDigits - 1;
  std::size_t i = 0;
  while (i < rows.size()) {
    if (rows[i].kind != KDel && rows[i].kind != KIns) {
      const Row& r = rows[i];
      newline();
      sb.push(border, sb.th_.diffMuted);
      if (r.num > 0) sb.push(numField(r.num) + " ", sb.th_.diffMuted);
      sb.push(r.line, roleOf(r.kind));
      ++i;
      continue;
    }
    std::size_t j = i;
    while (j < rows.size() && (rows[j].kind == KDel || rows[j].kind == KIns))
      ++j;
    std::vector<const Row*> lefts, rights;
    for (std::size_t k = i; k < j; ++k) {
      if (rows[k].kind == KDel) lefts.push_back(&rows[k]);
      else rights.push_back(&rows[k]);
    }
    const std::size_t n = lefts.size() > rights.size() ? lefts.size()
                                                       : rights.size();
    for (std::size_t k = 0; k < n; ++k) {
      newline();
      sb.push(border, sb.th_.diffMuted);
      if (k < lefts.size()) {
        const Row* lr = lefts[k];
        sb.push(numField(lr->num) + " ", sb.th_.diffMuted);
        sb.push(fit(lr->line, colL), roleOf(lr->kind));
      } else {
        sb.push(std::string(halfL, ' '), sb.th_.diffMuted);
      }
      sb.push("│", sb.th_.diffMuted);
      if (k < rights.size()) {
        const Row* rr = rights[k];
        sb.push(numField(rr->num) + " ", sb.th_.diffMuted);
        sb.push(fit(rr->line, colR), roleOf(rr->kind));
      } else {
        sb.push(std::string(halfR, ' '), sb.th_.diffMuted);
      }
    }
    i = j;
  }
  return sb.take();
}

// ---- json ----------------------------------------------------------------
inline StyledText highlightJson(const std::string& text, SpanBuilder& sb) {
  size_t i = 0;
  const size_t n = text.size();
  std::string plainRun;
  auto flushPlain = [&]() {
    sb.plain(plainRun);
    plainRun.clear();
  };
  while (i < n) {
    char ch = text[i];
    if (ch == '"') {
      flushPlain();
      size_t j = i + 1;
      std::string tok = "\"";
      while (j < n && text[j] != '"') {
        if (text[j] == '\\' && j + 1 < n) { tok += text.substr(j, 2); j += 2; }
        else tok += text[j++];
      }
      if (j < n) tok += '"';
      size_t k = j + 1;
      while (k < n && (text[k] == ' ' || text[k] == '\t')) ++k;
      sb.push(tok, (k < n && text[k] == ':') ? sb.th_.variable : sb.th_.string);
      i = j + 1;
      continue;
    }
    if (std::isdigit((unsigned char)ch) ||
        ((ch == '-') && i + 1 < n && std::isdigit((unsigned char)text[i + 1]))) {
      flushPlain();
      size_t j = i + 1;
      while (j < n && (std::isalnum((unsigned char)text[j]) || text[j] == '.' ||
                       text[j] == '-' || text[j] == '+' || text[j] == 'e' ||
                       text[j] == 'E'))
        ++j;
      sb.push(text.substr(i, j - i), sb.th_.number);
      i = j;
      continue;
    }
    if (std::isalpha((unsigned char)ch)) {
      size_t j = i;
      while (j < n && std::isalnum((unsigned char)text[j])) ++j;
      std::string word = text.substr(i, j - i);
      std::string w = lower(word);
      if (w == "true" || w == "false" || w == "null") {
        flushPlain();
        sb.push(word, sb.th_.keyword);
      } else {
        plainRun += word;
      }
      i = j;
      continue;
    }
    if (std::strchr("{}[]:,", ch)) {
      flushPlain();
      sb.push(std::string(1, ch), sb.th_.punct);
      ++i;
      continue;
    }
    plainRun += ch;
    ++i;
  }
  flushPlain();
  return sb.take();
}

// ---- yaml ----------------------------------------------------------------
inline StyledText highlightYaml(const std::string& text, SpanBuilder& sb) {
  std::istringstream is(text);
  std::string line;
  bool first = true;
  while (std::getline(is, line)) {
    if (!first) sb.plain("\n");
    first = false;
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '-')) {
      sb.plain(std::string(1, line[i]));
      ++i;
    }
    if (i < line.size() && line[i] == '#') {
      sb.push(line.substr(i), sb.th_.comment);
      continue;
    }
    size_t colon = line.find(':', i);
    if (colon != std::string::npos && colon > i) {
      size_t k = colon;
      while (k > i && line[k - 1] == ' ') --k;
      if (k > i) {
        sb.push(line.substr(i, k - i), sb.th_.variable);
        sb.push(line.substr(k, colon + 1 - k), sb.th_.punct);
        i = colon + 1;
      }
    }
    if (i < line.size()) {
      std::string rest = line.substr(i);
      size_t v = rest.find_first_not_of(" \t");
      if (v == std::string::npos) {
        sb.plain(rest);
      } else {
        sb.plain(rest.substr(0, v));
        std::string val = rest.substr(v);
        if (val[0] == '"' || val[0] == '\'')
          sb.push(val, sb.th_.string);
        else if (val[0] == '#')
          sb.push(val, sb.th_.comment);
        else
          sb.push(val, sb.th_.string);
      }
    }
  }
  return sb.take();
}

// ---- generic scanner (any registered LangSpec) ---------------------------
inline StyledText highlightGeneric(const std::string& text,
                                   const LangSpec& spec, SpanBuilder& sb) {
  size_t i = 0;
  const size_t n = text.size();
  std::string plainRun;
  auto flushPlain = [&]() {
    sb.plain(plainRun);
    plainRun.clear();
  };
  while (i < n) {
    char ch = text[i];
    if (!spec.lineComment.empty() &&
        text.compare(i, spec.lineComment.size(), spec.lineComment) == 0) {
      flushPlain();
      size_t j = text.find('\n', i);
      if (j == std::string::npos) j = n;
      sb.push(text.substr(i, j - i), sb.th_.comment);
      i = j;
      continue;
    }
    if (spec.blockComments && text.compare(i, 2, "/*") == 0) {
      flushPlain();
      size_t j = text.find("*/", i + 2);
      j = (j == std::string::npos) ? n : j + 2;
      sb.push(text.substr(i, j - i), sb.th_.comment);
      i = j;
      continue;
    }
    const bool isQuote = ch == '"' || ch == '\'' ||
                         spec.extraStringQuotes.find(ch) != std::string::npos;
    if (isQuote) {
      flushPlain();
      size_t j = i + 1;
      std::string tok(1, ch);
      while (j < n && text[j] != ch) {
        if (text[j] == '\\' && j + 1 < n) { tok += text.substr(j, 2); j += 2; }
        else tok += text[j++];
      }
      if (j < n) tok += ch;
      sb.push(tok, sb.th_.string);
      i = j + 1;
      continue;
    }
    if (isIdentChar(ch) && !std::isdigit((unsigned char)ch)) {
      size_t j = i;
      while (j < n && isIdentChar(text[j])) ++j;
      std::string word = text.substr(i, j - i);
      size_t k = j;
      while (k < n && (text[k] == ' ' || text[k] == '\t')) ++k;
      if (spec.keywords.count(word)) {
        flushPlain();
        sb.push(word, sb.th_.keyword);
      } else if (k < n && text[k] == '(') {
        flushPlain();
        sb.push(word, sb.th_.function);
      } else if (!word.empty() &&
                 (std::isupper((unsigned char)word[0]) ||
                  (word.size() > 2 && word[word.size() - 2] == '_' &&
                   word[word.size() - 1] == 't'))) {
        flushPlain();
        sb.push(word, sb.th_.type);
      } else {
        plainRun += word;
      }
      i = j;
      continue;
    }
    if (std::isdigit((unsigned char)ch)) {
      flushPlain();
      size_t j = i + 1;
      while (j < n && (std::isalnum((unsigned char)text[j]) || text[j] == '.' ||
                       text[j] == 'x' || text[j] == 'X'))
        ++j;
      sb.push(text.substr(i, j - i), sb.th_.number);
      i = j;
      continue;
    }
    if (std::strchr("+-*/%=<>!&|^~?:", ch)) {
      flushPlain();
      sb.push(std::string(1, ch), sb.th_.op);
      ++i;
      continue;
    }
    if (std::strchr("(){}[];,.", ch)) {
      flushPlain();
      sb.push(std::string(1, ch), sb.th_.punct);
      ++i;
      continue;
    }
    plainRun += ch;
    ++i;
  }
  flushPlain();
  return sb.take();
}

}  // namespace mini_detail

// Highlight `text` as `lang` (fence language or file extension; unknown →
// plain). `dimBase` + `alpha < 1` renders opencode's "subtle" mode (every
// fg mixed toward dimBase — reasoning bodies use alpha 0.6).
inline StyledText highlightCode(const std::string& text, const std::string& lang,
                                const MiniTheme& th = MiniTheme(),
                                const Color* dimBase = nullptr,
                                double alpha = 1.0,
                                int width = 0) {
  using namespace mini_detail;
  SpanBuilder sb(th, dimBase, alpha);
  const std::string l = canonLang(lang);
  if (l == "diff") return highlightDiff(text, sb, width);
  if (l == "json") return highlightJson(text, sb);
  if (l == "yaml") return highlightYaml(text, sb);
  const LangSpec* spec = specFor(l);
  if (!spec) {
    StyledText out;
    out.add(text);
    return out;
  }
  return highlightGeneric(text, *spec, sb);
}

// Append one StyledText's spans into another (StyledText lacks an append).
// THE FLAGS SURVIVE (the 2026-12-26 full-rendering fix — the 2026-12-13
// ledger's deferred observation, closed): the old copy took text+color and
// DROPPED bold — every markdown row in the app (agent replies INCLUDED)
// rendered the heading/strong roles by color only. The renderers' whole
// flag surface is BOLD (nothing emits italic/underline, and StyledText has
// no colored_italic builder) — a future emitter of those flags extends this
// seam and the vendored builder set together. The twin in MbPart
// (src/tui/mb_part.h) carries the same rule.
inline void appendSpans(StyledText& dst, const StyledText& src) {
  for (const auto& sp : src.spans()) {
    if (sp.bold && !sp.color.is_default)
      dst.colored_bold(sp.text, sp.color);
    else if (sp.bold)
      dst.bold(sp.text);
    else if (sp.color.is_default)
      dst.add(sp.text);
    else
      dst.colored(sp.text, sp.color);
  }
}

// Render markdown prose: fenced code blocks → highlightCode (fence lang),
// headings bold+tinted, `inline code`, **strong**, [text](link), > quotes.
//
// opencode's model, ported faithfully: the WHOLE body carries a muted base
// (`proseFg` — textMuted in their theme; our input_placeholder), and the
// markdown/syntax roles tint ON TOP, mixed toward `dimBase` at `alpha`
// (their thinkingOpacity=0.6). Emitted prose spans are EXPLICITLY
// proseFg-colored — default-colored spans would inherit the Paragraph's
// full-brightness foreground, which is the "white body" bug.
inline StyledText renderMarkdown(const std::string& md,
                                 const MiniTheme& th = MiniTheme(),
                                 const Color proseFg = Color(),
                                 const Color* dimBase = nullptr,
                                 double alpha = 1.0) {
  using namespace mini_detail;
  StyledText out;
  auto tinted = [&](const Color& role) {
    return (dimBase && alpha < 1.0) ? mix(role, *dimBase, alpha) : role;
  };
  const bool hasProse = !proseFg.is_default;
  auto prose = [&](const std::string& t) {
    if (t.empty()) return;
    if (hasProse) out.colored(t, proseFg);
    else out.add(t);
  };
  std::istringstream is(md);
  std::string line;
  bool first = true;
  bool inFence = false;
  std::string fenceLang;
  std::string fenceBuf;
  while (std::getline(is, line)) {
    if (inFence) {
      if (line.rfind("```", 0) == 0) {
        // Close: fence lines each ended with '\n', so strip the final one
        // — the next markdown line re-adds its separator.
        if (!fenceBuf.empty() && fenceBuf.back() == '\n') fenceBuf.pop_back();
        StyledText code = highlightCode(fenceBuf, fenceLang, th, dimBase, alpha);
        appendSpans(out, code);
        inFence = false;
        continue;
      }
      fenceBuf += line;
      fenceBuf += '\n';
      continue;
    }
    if (!first) prose("\n");
    first = false;
    if (line.rfind("```", 0) == 0) {
      inFence = true;
      fenceLang = line.size() > 3 ? line.substr(3) : "";
      fenceBuf.clear();
      continue;
    }
    // Heading.
    if (!line.empty() && line[0] == '#') {
      size_t h = line.find_first_not_of('#');
      if (h != std::string::npos && (h >= line.size() || line[h] == ' ')) {
        // THE MARKER IS STRIPPED (the 2026-12-26 full-rendering fix — the
        // operator's report: "## tags not being parsed"): the heading TEXT
        // renders bold+tinted, the hashes do not. One space after the
        // hashes is consumed (the commonmark boundary above); a hash-only
        // line has no text and paints nothing.
        size_t start = (h < line.size()) ? h + 1 : h;
        out.colored_bold(line.substr(start), tinted(th.mdHeading));
        continue;
      }
    }
    // Blockquote.
    if (line.rfind("> ", 0) == 0 || line == ">") {
      out.colored(line, tinted(th.mdQuote));
      continue;
    }
    // Inline: `code`, **strong**, [text](url).
    size_t i = 0;
    const size_t n = line.size();
    std::string plainBuf;
    auto flush = [&]() {
      prose(plainBuf);
      plainBuf.clear();
    };
    while (i < n) {
      if (line[i] == '`') {
        size_t j = line.find('`', i + 1);
        if (j != std::string::npos) {
          flush();
          out.colored(line.substr(i, j - i + 1), tinted(th.mdCode));
          i = j + 1;
          continue;
        }
      }
      if (line.compare(i, 2, "**") == 0) {
        size_t j = line.find("**", i + 2);
        if (j != std::string::npos) {
          flush();
          out.colored_bold(line.substr(i + 2, j - i - 2), tinted(th.mdStrong));
          i = j + 2;
          continue;
        }
      }
      if (line[i] == '[') {
        size_t close = line.find(']', i);
        size_t open = (close == std::string::npos)
                          ? std::string::npos
                          : line.find('(', close + 1);
        if (open == close + 1) {
          size_t shut = line.find(')', open);
          if (shut != std::string::npos) {
            flush();
            out.colored(line.substr(i + 1, close - i - 1), tinted(th.mdLink));
            i = shut + 1;
            continue;
          }
        }
      }
      plainBuf += line[i];
      ++i;
    }
    flush();
  }
  if (inFence && !fenceBuf.empty()) {
    // Unterminated fence (mid-stream render): highlight what we have.
    if (fenceBuf.back() == '\n') fenceBuf.pop_back();
    StyledText code = highlightCode(fenceBuf, fenceLang, th, dimBase, alpha);
    appendSpans(out, code);
  }
  return out;
}

}  // namespace nexus

#endif  // NEXUS_TUI_MINI_HIGHLIGHT_H
