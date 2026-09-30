// Skill manager tests — qt-irc-test port contract + the deepseek
// catalog/body two-phase split. Pure logic: writes scratch SKILL.md files
// under a temp dir; no network, no DB, no TUI.

#include "tools/skill_manager.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>  // getpid for the unique scratch dir

namespace fs = std::filesystem;
using nexus::SkillManager;

namespace {

fs::path g_root;

void writeSkill(const fs::path& dir, const std::string& content) {
  fs::create_directories(dir);
  std::ofstream f(dir / "SKILL.md", std::ios::binary);
  f << content;
}

std::string makeBody(const std::string& name, const std::string& desc,
                     const std::string& body,
                     const std::string& extra = "") {
  return "---\nname: " + name + "\ndescription: " + desc + "\n" + extra +
         "---\n" + body;
}

// --- parsing --------------------------------------------------------------

void test_parse_basic() {
  fs::path dir = g_root / "basic" / "alpha";
  writeSkill(dir, makeBody("alpha", "first skill", "BODY HERE\nline2\n"));

  SkillManager sm;
  sm.setSkillsDir((g_root / "basic").string());
  auto r = sm.loadSkill("alpha");
  assert(r.ok && "basic load must succeed");
  assert(r.skillName == "alpha");
  assert(sm.hasSkill("alpha"));
  const SkillManager& csm = sm;
  auto list = csm.listSkills();
  assert(list.size() == 1);
  assert(list[0]->description == "first skill");
  // Body is verbatim after closing ---.
  assert(list[0]->body.find("BODY HERE") == 0);
  assert(list[0]->body.find("line2") != std::string::npos);
}

void test_parse_normalization() {
  // "My  Skill" and "my skill" must collide (whitespace stripped, lowercase).
  fs::path base = g_root / "norm";
  writeSkill(base / "one", makeBody("My  Skill", "d1", "b"));
  SkillManager sm;
  sm.setSkillsDir(base.string());
  auto r = sm.loadSkill("one");
  assert(r.ok);
  assert(r.skillName == "myskill");
  assert(sm.hasSkill("my skill"));
  assert(sm.hasSkill("MY SKILL"));
}

void test_parse_requires_name_and_description() {
  fs::path base = g_root / "required";
  writeSkill(base / "noname", "---\ndescription: x\n---\nbody\n");
  writeSkill(base / "nodesc", "---\nname: nodesc\n---\nbody\n");
  SkillManager sm;
  sm.setSkillsDir(base.string());
  assert(!sm.loadSkill("noname").ok);
  assert(!sm.loadSkill("nodesc").ok);
  assert(sm.listSkills().empty());
}

void test_parse_errors() {
  fs::path base = g_root / "errors";
  writeSkill(base / "nodash", "name: x\ndescription: y\nbody");
  writeSkill(base / "unclosed", "---\nname: unclosed\ndescription: d\n");
  SkillManager sm;
  sm.setSkillsDir(base.string());
  assert(!sm.loadSkill("nodash").ok);
  assert(!sm.loadSkill("unclosed").ok);
}

void test_unknown_keys_warn_but_load() {
  fs::path base = g_root / "unknown";
  writeSkill(base / "odd",
             makeBody("odd", "d", "b", "bogus_key: whatever\n"));
  SkillManager sm;
  sm.setSkillsDir(base.string());
  assert(sm.loadSkill("odd").ok);
}

void test_malformed_line_in_frontmatter_skipped() {
  fs::path base = g_root / "malformed";
  writeSkill(base / "m", "---\nname: m\na line without a colon\ndescription: "
                        "d\n---\nbody\n");
  SkillManager sm;
  sm.setSkillsDir(base.string());
  assert(sm.loadSkill("m").ok);
}

// --- scan + autoload gating ------------------------------------------------

void test_load_all_and_autoload_gate() {
  fs::path base = g_root / "scan";
  writeSkill(base / "yes", makeBody("yes", "d", "b"));
  writeSkill(base / "staged",
             makeBody("staged", "d", "b", "autoload: false\n"));
  fs::create_directories(base / "notaskill");  // no SKILL.md inside

  SkillManager sm;
  sm.setSkillsDir(base.string());
  auto r = sm.loadAllFromDir();
  assert(r.ok);
  assert(sm.hasSkill("yes"));
  assert(!sm.hasSkill("staged") && "autoload:false stays on disk");
  assert(r.parsedFields.find("autoload-disabled") != std::string::npos);
  // Explicit load still works for a staged skill.
  assert(sm.loadSkill("staged").ok);
  assert(sm.hasSkill("staged"));
}

void test_missing_dir_is_tolerated() {
  SkillManager sm;
  sm.setSkillsDir((g_root / "does-not-exist").string());
  auto r = sm.loadAllFromDir();
  assert(r.ok && "absent dir is not an error (fresh installs)");
}

// --- upsert + precedence ---------------------------------------------------

void test_upsert_project_wins() {
  // Chained discovery: user dir first, project dir last — same-dir-manager
  // trick: reuse ONE manager across two setSkillsDir scans.
  fs::path user = g_root / "prec-user";
  fs::path proj = g_root / "prec-proj";
  writeSkill(user / "shared", makeBody("shared", "user-desc", "USER BODY"));
  writeSkill(proj / "shared", makeBody("shared", "proj-desc", "PROJ BODY"));

  SkillManager sm;
  sm.setSkillsDir(user.string());
  sm.loadAllFromDir();
  sm.setSkillsDir(proj.string());
  sm.loadAllFromDir();

  std::string out, err;
  assert(sm.getSkillBody("shared", out, err));
  assert(out.find("PROJ BODY") != std::string::npos &&
         "project skill must win the collision");
  assert(out.find("USER BODY") == std::string::npos);
  // Body envelope is tagged with name + source.
  assert(out.find("<skill name=\"shared\"") == 0);
  assert(out.find("</skill>") != std::string::npos);
  // Exactly one skill in the registry after the upsert.
  assert(sm.listSkills().size() == 1);
}

void test_unload() {
  fs::path base = g_root / "unload";
  writeSkill(base / "gone", makeBody("gone", "d", "b"));
  SkillManager sm;
  sm.setSkillsDir(base.string());
  sm.loadAllFromDir();
  assert(sm.hasSkill("gone"));
  assert(sm.unloadSkill("gone"));
  assert(!sm.hasSkill("gone"));
  assert(!sm.unloadSkill("gone") && "second unload returns false");
}

// --- catalog / body two-phase ----------------------------------------------

void test_catalog_lists_enabled_only() {
  fs::path base = g_root / "catalog";
  writeSkill(base / "shown", makeBody("shown", "shows up", "b",
                                      "when_to_use: when editing foo\n"));
  writeSkill(base / "hidden",
             makeBody("hidden", "does not", "b", "enabled: false\n"));

  SkillManager sm;
  sm.setSkillsDir(base.string());
  sm.loadAllFromDir();

  std::string catalog = sm.buildCatalogBlock();
  assert(catalog.find("shown: shows up") != std::string::npos);
  assert(catalog.find("when editing foo") != std::string::npos);
  assert(catalog.find("hidden") == std::string::npos &&
         "disabled skills never enter the standing prompt");

  // And the tool rejects them.
  std::string out, err;
  assert(!sm.getSkillBody("hidden", out, err));
  assert(err.find("disabled") != std::string::npos);
}

void test_catalog_order_and_empty() {
  SkillManager empty;
  assert(empty.buildCatalogBlock().empty());

  fs::path base = g_root / "order";
  writeSkill(base / "b_skill", makeBody("b_skill", "second?", "b"));
  writeSkill(base / "a_skill", makeBody("a_skill", "first?", "b"));
  SkillManager sm;
  sm.setSkillsDir(base.string());
  // Load order is explicitly name-by-name to make the expectation stable
  // (directory iteration order is not).
  auto r1 = sm.loadSkill("a_skill");
  auto r2 = sm.loadSkill("b_skill");
  assert(r1.ok && r2.ok);
  std::string catalog = sm.buildCatalogBlock();
  auto pa = catalog.find("a_skill");
  auto pb = catalog.find("b_skill");
  assert(pa != std::string::npos && pb != std::string::npos);
  assert(pa < pb && "catalog preserves load order");
}

void test_get_body_unknown_lists_available() {
  fs::path base = g_root / "unknown-name";
  writeSkill(base / "exists", makeBody("exists", "d", "b"));
  SkillManager sm;
  sm.setSkillsDir(base.string());
  sm.loadAllFromDir();
  std::string out, err;
  assert(!sm.getSkillBody("nope", out, err));
  assert(err.find("available: exists") != std::string::npos &&
         "unknown names self-correct with the available list");
}

}  // namespace

int main() {
  g_root = fs::temp_directory_path() /
           ("nexus-skills-test-" + std::to_string(::getpid()));
  fs::remove_all(g_root);
  fs::create_directories(g_root);

  // House style: asserts abort the process → non-zero exit → ctest marks
  // the binary failed. No runner magic.
  test_parse_basic();
  test_parse_normalization();
  test_parse_requires_name_and_description();
  test_parse_errors();
  test_unknown_keys_warn_but_load();
  test_malformed_line_in_frontmatter_skipped();
  test_load_all_and_autoload_gate();
  test_missing_dir_is_tolerated();
  test_upsert_project_wins();
  test_unload();
  test_catalog_lists_enabled_only();
  test_catalog_order_and_empty();
  test_get_body_unknown_lists_available();

  fs::remove_all(g_root);
  std::printf("skill_manager: all passed\n");
  return 0;
}
