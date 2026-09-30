// Ported from qt-irc-test src/bot/skill_manager.cpp (2026-09-23), trimmed
// to the prompt-only core: no Pike backends, no IRC command dispatch —
// parse + registry + catalog + tagged body only. See the header for the
// file format and the two-phase rationale.

#include "tools/skill_manager.h"

#include "core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace nexus {

namespace fs = std::filesystem;

namespace {

std::string trim(const std::string& s) {
  size_t b = 0;
  while (b < s.size() &&
         (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
    ++b;
  size_t e = s.size();
  while (e > b &&
         (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
          s[e - 1] == '\n'))
    --e;
  return s.substr(b, e - b);
}

bool parseBool(const std::string& val, const char* key, bool& out) {
  if (val == "true") { out = true; return true; }
  if (val == "false") { out = false; return true; }
  Logger::log(std::string(key) + " must be true/false, got: \"" + val + "\"",
              Logger::WARN, "skills");
  return false;
}

}  // namespace

std::string SkillManager::normalizeName(const std::string& name) {
  // Lowercase; strip whitespace so "My Skill" and "my skill" collide —
  // prevents two skills on disk whose names differ only by their spacing.
  std::string out;
  out.reserve(name.size());
  for (char c : name) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    out.push_back((char)std::tolower((unsigned char)c));
  }
  return out;
}

// Hand-rolled frontmatter parser (no YAML dep). Body is everything after the
// closing `---` line, VERBATIM — exact bytes are part of the skill contract
// (the tool returns them untagged-modified).
std::optional<Skill> SkillManager::parseSkillFile(const std::string& path,
                                                  std::string& error) const {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    error = "cannot open file: " + path;
    return std::nullopt;
  }
  std::stringstream ss;
  ss << f.rdbuf();
  std::string content = ss.str();

  // Strip optional BOM, then leading whitespace before the opening ---.
  if (content.size() >= 3 && (unsigned char)content[0] == 0xEF &&
      (unsigned char)content[1] == 0xBB && (unsigned char)content[2] == 0xBF) {
    content.erase(0, 3);
  }
  size_t i = 0;
  while (i < content.size() && (content[i] == ' ' || content[i] == '\t' ||
                                content[i] == '\n' || content[i] == '\r')) {
    ++i;
  }
  content.erase(0, i);

  if (content.rfind("---", 0) != 0) {
    error = "missing opening ---";
    return std::nullopt;
  }
  size_t first_nl = content.find('\n');
  if (first_nl == std::string::npos) {
    error = "missing opening newline after ---";
    return std::nullopt;
  }

  Skill skill;
  skill.source_path = path;
  bool saw_name = false, saw_desc = false;

  std::istringstream lines(content.substr(first_nl + 1));
  std::string line;
  std::string body_acc;
  bool frontmatter_done = false;

  while (std::getline(lines, line)) {
    if (frontmatter_done) break;
    std::string t = trim(line);
    if (t == "---") {
      frontmatter_done = true;
      std::string rest;
      while (std::getline(lines, line)) {
        if (!rest.empty()) rest += "\n";
        rest += line;
      }
      body_acc = rest;
      break;
    }
    size_t colon = line.find(':');
    if (colon == std::string::npos) {
      // A stray/non-key line in frontmatter is skipped, not fatal: minor
      // authoring noise shouldn't kill the whole skill.
      Logger::log("malformed frontmatter line skipped: \"" + line + "\"",
                  Logger::WARN, "skills");
      continue;
    }
    std::string key = trim(line.substr(0, colon));
    std::string val = trim(line.substr(colon + 1));
    if (key == "name") {
      skill.name = normalizeName(val);
      saw_name = !skill.name.empty();
    } else if (key == "description") {
      skill.description = val;
      saw_desc = !val.empty();
    } else if (key == "when_to_use") {
      skill.when_to_use = val;
    } else if (key == "user_invocable") {
      bool b = skill.user_invocable;
      parseBool(val, "user_invocable", b);
      skill.user_invocable = b;
    } else if (key == "enabled") {
      bool b = skill.enabled;
      parseBool(val, "enabled", b);
      skill.enabled = b;
    } else if (key == "autoload") {
      bool b = skill.autoload;
      parseBool(val, "autoload", b);
      skill.autoload = b;
    } else {
      Logger::log("unknown frontmatter key ignored: \"" + key + "\"",
                  Logger::WARN, "skills");
    }
  }

  if (!frontmatter_done) {
    error = "missing closing ---";
    return std::nullopt;
  }
  if (!saw_name) {
    error = "missing name in frontmatter";
    return std::nullopt;
  }
  if (!saw_desc) {
    error = "missing description in frontmatter";
    return std::nullopt;
  }
  skill.body = body_acc;
  return skill;
}

SkillReloadReport SkillManager::loadSkill(const std::string& name) {
  SkillReloadReport rpt;
  if (name.empty()) {
    rpt.error = "empty skill name";
    return rpt;
  }
  if (skillsDir_.empty()) {
    rpt.error = "skillsDir not set";
    return rpt;
  }
  fs::path skillPath = fs::path(skillsDir_) / name / "SKILL.md";
  std::string parse_err;
  std::optional<Skill> parsed = parseSkillFile(skillPath.string(), parse_err);
  if (!parsed) {
    rpt.error = parse_err;
    Logger::log("skill load failed: " + name + " — " + parse_err,
                Logger::WARN, "skills");
    return rpt;
  }

  std::string normalized = parsed->name;
  size_t desc_len, body_len;
  {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = skills_.find(normalized);
    if (it != skills_.end()) {
      loadOrder_.erase(
          std::remove(loadOrder_.begin(), loadOrder_.end(), normalized),
          loadOrder_.end());
    }
    skills_[normalized] = std::move(*parsed);
    loadOrder_.push_back(normalized);
    // Capture report sizes inside the lock — the registry can be mutated on
    // another thread the moment we release.
    desc_len = skills_[normalized].description.size();
    body_len = skills_[normalized].body.size();
  }

  rpt.ok = true;
  rpt.skillName = normalized;
  rpt.parsedFields = normalized + " (desc=" + std::to_string(desc_len) +
                     "ch, body=" + std::to_string(body_len) + "b)";
  Logger::log("skill loaded: " + rpt.parsedFields, Logger::INFO, "skills");
  return rpt;
}

bool SkillManager::unloadSkill(const std::string& name) {
  std::string normalized = normalizeName(name);
  if (normalized.empty()) return false;
  std::unique_lock<std::shared_mutex> lock(mutex_);
  auto it = skills_.find(normalized);
  if (it == skills_.end()) return false;
  skills_.erase(it);
  loadOrder_.erase(
      std::remove(loadOrder_.begin(), loadOrder_.end(), normalized),
      loadOrder_.end());
  Logger::log("skill unloaded: " + normalized, Logger::INFO, "skills");
  return true;
}

std::vector<const Skill*> SkillManager::listSkills() const {
  std::shared_lock<std::shared_mutex> lock(mutex_);
  std::vector<const Skill*> out;
  out.reserve(loadOrder_.size());
  for (const std::string& n : loadOrder_) {
    auto it = skills_.find(n);
    if (it != skills_.end()) out.push_back(&it->second);
  }
  return out;
}

bool SkillManager::hasSkill(const std::string& name) const {
  std::string normalized = normalizeName(name);
  if (normalized.empty()) return false;
  std::shared_lock<std::shared_mutex> lock(mutex_);
  return skills_.find(normalized) != skills_.end();
}

SkillReloadReport SkillManager::loadAllFromDir() {
  SkillReloadReport rpt;
  rpt.ok = true;  // ok=true means "we tried"; per-skill errors stay in logs
  if (skillsDir_.empty()) {
    rpt.error = "skillsDir not set";
    rpt.ok = false;
    return rpt;
  }
  fs::path dir(skillsDir_);
  if (!fs::exists(dir) || !fs::is_directory(dir)) {
    // NOT an error state for the caller: an install simply has no skills
    // there yet. Log at INFO and return ok with empty fields.
    Logger::log("skills dir absent (ok): " + skillsDir_, Logger::INFO,
                "skills");
    rpt.ok = true;
    return rpt;
  }
  std::error_code ec;
  std::vector<std::string> loaded_names;
  std::vector<std::string> skipped_names;
  for (auto& entry : fs::directory_iterator(dir, ec)) {
    if (ec) break;
    if (!entry.is_directory()) continue;
    fs::path skill_md = entry.path() / "SKILL.md";
    if (!fs::exists(skill_md)) continue;
    std::string name = entry.path().filename().string();
    // Peek-parse so `autoload: false` staging is honored without an upsert
    // round-trip; peek failures are logged+skipped (no registry taint).
    std::string peek_err;
    std::optional<Skill> peeked = parseSkillFile(skill_md.string(), peek_err);
    if (!peeked) {
      Logger::log("autoload peek failed for " + name + ": " + peek_err,
                  Logger::WARN, "skills");
      continue;
    }
    if (!peeked->autoload) {
      skipped_names.push_back(name);
      continue;
    }
    SkillReloadReport sub = loadSkill(name);
    if (sub.ok) loaded_names.push_back(sub.skillName);
  }
  std::string summary =
      "loaded " + std::to_string(loaded_names.size()) + " skill(s):";
  for (const auto& n : loaded_names) summary += " " + n;
  if (!skipped_names.empty()) {
    summary += " | autoload-disabled:";
    for (const auto& n : skipped_names) summary += " " + n;
  }
  rpt.parsedFields = summary;
  Logger::log(summary, Logger::INFO, "skills");
  return rpt;
}

std::string SkillManager::buildCatalogBlock() const {
  std::shared_lock<std::shared_mutex> lock(mutex_);
  std::string out;
  for (const std::string& n : loadOrder_) {
    auto it = skills_.find(n);
    if (it == skills_.end()) continue;
    if (!it->second.enabled) continue;
    out += "- " + it->second.name + ": " + it->second.description;
    if (!it->second.when_to_use.empty())
      out += " (" + it->second.when_to_use + ")";
    out += "\n";
  }
  return out;
}

bool SkillManager::getSkillBody(const std::string& name, std::string& out,
                                std::string& error) const {
  std::string normalized = normalizeName(name);
  if (normalized.empty()) {
    error = "empty skill name";
    return false;
  }
  std::shared_lock<std::shared_mutex> lock(mutex_);
  auto it = skills_.find(normalized);
  if (it == skills_.end()) {
    std::string known;
    for (const auto& n : loadOrder_)
      known += (known.empty() ? "" : ", ") + n;
    error = "no such skill: " + normalized +
            (known.empty() ? "" : " (available: " + known + ")");
    return false;
  }
  if (!it->second.enabled) {
    error = "skill is disabled: " + normalized;
    return false;
  }
  const Skill& sk = it->second;
  // Tagged envelope per deepseek-harness tool-skill: delimiters keep the
  // body attributable and let the model disambiguate instructions from
  // conversation turns. Trailing note anchors the reading as live tooling.
  out = "<skill name=\"" + sk.name + "\" source=\"" + sk.source_path +
        "\">\n" + sk.body +
        "\n</skill>\nSkill content is now active for this session.";
  return true;
}

}  // namespace nexus
