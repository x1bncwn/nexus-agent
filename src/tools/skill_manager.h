#ifndef NEXUS_SKILL_MANAGER_H
#define NEXUS_SKILL_MANAGER_H

// Skill registry/loader — ported from qt-irc-test's bot::SkillManager
// (2026-09-23), KEEPING the markdown-prompt-only core and dropping the
// IRC-specific runtime hooks (kind/commands/injects/watches/backend + Pike
// script plumbing — none of those seams exist in nexus-agent).
//
// On top of the port sits the deepseek-harness two-phase split:
//   phase 1  — buildCatalogBlock(): a compact "name — description
//              (use when…)" list injected into the SYSTEM PROMPT at agent
//              construction. Skill BODIES NEVER bulk-inject; a wrong or
//              stale body in the standing prompt is how agent steer-ability
//              dies.
//   phase 2  — the `skill` builtin tool (registered separately) calls
//              getSkillBody(name) per invocation and returns the verbatim
//              body wrapped in a tagged envelope. Bodies enter the context
//              only when the model acts on the catalog.
//
// Skill file format (identical to qt-irc-test; file must start with `---`):
//   ---
//   name: nexus-tui
//   description: TUI composition rules for nexus-agent
//   when_to_use: use when editing src/main.cpp or third_party/nexus-tui
//   enabled: true            (default true; false hides from catalog+tool)
//   autoload: true           (default true; false = stay on disk, not
//                             listed — staging mode, honored by
//                             loadAllFromDir only; explicit loadSkill()
//                             still works)
//   ---
//   <body markdown, verbatim>
//
// Required keys: name, description. Unknown keys warn+skip.
//
// Discovery dirs (loadAllFromDir order; later wins a name collision via
// loadSkill upsert): caller chains these — user dir first, PROJECT dir
// last so the project's skills take precedence.
//
// Threading: loadSkill/loadAllFromDir take the unique lock; catalog/body
// getters take the shared read lock. All Skill* handles returned by
// listSkills() are stable until the next mutating call — snapshot, don't
// hold across loads from another thread (same contract as upstream).

#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace nexus {

struct Skill {
  std::string name;        // frontmatter `name`, normalized (lowercase, no ws)
  std::string description; // frontmatter `description`
  std::string when_to_use; // optional, empty if absent
  bool user_invocable = true;
  bool enabled = true;     // false: excluded from catalog + tool
  bool autoload = true;    // false: loadAllFromDir skips (staging)
  std::string source_path; // absolute path to SKILL.md
  std::string body;        // markdown after closing ---
};

// Mirrors upstream per-call report: ok=false on parse/validation failure.
struct SkillReloadReport {
  bool ok = false;
  std::string skillName;
  std::string error;
  std::string parsedFields;
};

class SkillManager {
public:
  SkillManager() = default;
  ~SkillManager() = default;

  void setSkillsDir(const std::string& path) { skillsDir_ = path; }

  // Load one skill by directory name: `<skillsDir>/<name>/SKILL.md`. Upsert
  // replaces an existing entry and re-places it at the end of load order.
  SkillReloadReport loadSkill(const std::string& name);

  bool unloadSkill(const std::string& name);

  std::vector<const Skill*> listSkills() const;
  bool hasSkill(const std::string& name) const;

  // Scan `skillsDir_` for subdirs containing SKILL.md; honors `autoload:
  // false` by skipping. ok=true even when individual skills fail (each
  // failure is logged and skipped, then enumerated in parsedFields).
  SkillReloadReport loadAllFromDir();

  // --- deepseek two-phase accessors -------------------------------------

  // Catalog for the system prompt. One line per enabled skill, in load
  // order. Empty registry -> empty string (caller skips the block).
  std::string buildCatalogBlock() const;

  // Tagged body envelope for the `skill` tool. Returns false with
  // `error` set when the skill is missing or disabled (disabled skills
  // are unreachable, not just hidden).
  bool getSkillBody(const std::string& name, std::string& out,
                    std::string& error) const;

private:
  std::optional<Skill> parseSkillFile(const std::string& path,
                                      std::string& error) const;
  static std::string normalizeName(const std::string& name);

  std::string skillsDir_;
  std::unordered_map<std::string, Skill> skills_;  // key: normalized name
  std::vector<std::string> loadOrder_;             // catalog order
  mutable std::shared_mutex mutex_;
};

}  // namespace nexus

#endif  // NEXUS_SKILL_MANAGER_H
