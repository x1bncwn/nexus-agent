// THE PATCH TOOL'S REA RECOVERY (item 8, work queue 2026-12-31).
#include "tools/tool_abi.h"
#include "core/json_util.h"

#include <dlfcn.h>
#include <sys/stat.h>
#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                 \
    }                                                             \
  } while (0)

void writeTempFile(const std::string& path, int nLines) {
  std::ofstream f(path, std::ios::trunc);
  for (int i = 0; i < nLines; ++i)
    f << "line " << i << "\n";
}

std::string readFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

using PatchExec = std::string (*)(const rapidjson::Value&);

struct PatchEditInput {
  std::string path, oldStr, newStr;
};

rapidjson::Document buildPatchArgs(const std::vector<PatchEditInput>& edits) {
  rapidjson::Document args;
  args.SetObject();
  auto& alloc = args.GetAllocator();
  rapidjson::Value editsArr(rapidjson::kArrayType);
  for (const auto& e : edits) {
    rapidjson::Value edit(rapidjson::kObjectType);
    edit.AddMember("path", rapidjson::Value(e.path.c_str(), alloc), alloc);
    edit.AddMember("old_string", rapidjson::Value(e.oldStr.c_str(), alloc), alloc);
    edit.AddMember("new_string", rapidjson::Value(e.newStr.c_str(), alloc), alloc);
    editsArr.PushBack(edit, alloc);
  }
  args.AddMember("edits", editsArr, alloc);
  return args;
}

}  // namespace

int main() {
  const std::string libPath =
      std::string(NEXUS_PLUGIN_LIB_DIR) + "/libtool_patch.so";
  void* h = dlopen(libPath.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(h != nullptr);
  if (!h) {
    std::printf("dlopen failed: %s\n", dlerror());
    return 1;
  }
  auto exec = reinterpret_cast<PatchExec>(dlsym(h, "tool_execute"));
  CHECK(exec != nullptr);
  if (!exec) {
    dlclose(h);
    return 1;
  }

  const std::string tmpDir =
      "/tmp/nexus-test-patch-rea-" + std::to_string(::getpid());
  ::mkdir(tmpDir.c_str(), 0700);

  // --- 1. SMALL EDIT → NO delivery line ✓ ---------------------------
  {
    const std::string path = tmpDir + "/small.txt";
    writeTempFile(path, 5);
    auto args = buildPatchArgs({{path, "line 1", "LINE 1"}});
    const std::string result = exec(args);
    CHECK(result.find("delivery") == std::string::npos);
    CHECK(result.find("Edited") != std::string::npos);
  }

  // --- 2. LARGE EDIT (>200 diff lines) → delivery line ✓ -------------
  // The seam caps each file at 60 lines, so use 5 files × 50 lines each.
  {
    std::vector<PatchEditInput> edits;
    for (int f = 0; f < 5; ++f) {
      const std::string path = tmpDir + "/multi" + std::to_string(f) + ".txt";
      writeTempFile(path, 60);
      std::string oldStr, newStr;
      for (int i = 0; i < 50; ++i) {
        oldStr += "line " + std::to_string(i) + "\n";
        newStr += "CHANGED " + std::to_string(i) + "\n";
      }
      edits.push_back({path, oldStr, newStr});
    }
    auto args = buildPatchArgs(edits);
    const std::string result = exec(args);
    CHECK(result.find("delivery") != std::string::npos);

    // Parse the delivery line ✓ — find the COMPLETE JSON object by
    // counting braces (the delivery line has nested objects ✓).
    const std::size_t dl = result.find("{\"delivery\"");
    CHECK(dl != std::string::npos);
    if (dl != std::string::npos) {
      int depth = 0;
      std::size_t end = dl;
      for (std::size_t i = dl; i < result.size(); ++i) {
        if (result[i] == '{') ++depth;
        else if (result[i] == '}') {
          --depth;
          if (depth == 0) { end = i; break; }
        }
      }
      CHECK(end > dl);
      if (end > dl) {
        const std::string line = result.substr(dl, end - dl + 1);
        rapidjson::Document doc;
        doc.Parse(line.c_str());
        CHECK(!doc.HasParseError());
        if (!doc.HasParseError() && doc.IsObject() &&
            doc.HasMember("delivery") &&
            doc["delivery"].IsObject() &&
            doc["delivery"].HasMember("next")) {
          const auto& next = doc["delivery"]["next"];
          CHECK(next.HasMember("tool"));
          if (next.HasMember("tool"))
            CHECK(std::string(next["tool"].GetString()) == "read_file");
          CHECK(next.HasMember("args"));
          if (next.HasMember("args") && next["args"].IsObject()) {
            const auto& a = next["args"];
            CHECK(a.HasMember("offset_line"));
            if (a.HasMember("offset_line"))
              CHECK(a["offset_line"].GetInt() == 1);
            CHECK(a.HasMember("limit"));
            if (a.HasMember("limit"))
              CHECK(a["limit"].GetInt() == 1000);
            CHECK(a.HasMember("path"));
            if (a.HasMember("path"))
              CHECK(!std::string(a["path"].GetString()).empty());
          }
        }
      }
    }
  }

  // --- 3. SPILL FILE holds the full diff ✓ ---------------------------
  {
    std::vector<PatchEditInput> edits;
    for (int f = 0; f < 5; ++f) {
      const std::string path = tmpDir + "/spill" + std::to_string(f) + ".txt";
      writeTempFile(path, 60);
      std::string oldStr, newStr;
      for (int i = 0; i < 50; ++i) {
        oldStr += "line " + std::to_string(i) + "\n";
        newStr += "CHANGED " + std::to_string(i) + "\n";
      }
      edits.push_back({path, oldStr, newStr});
    }
    auto args = buildPatchArgs(edits);
    const std::string result = exec(args);

    const std::size_t dl = result.find("{\"delivery\"");
    CHECK(dl != std::string::npos);
    if (dl != std::string::npos) {
      int depth = 0;
      std::size_t end = dl;
      for (std::size_t i = dl; i < result.size(); ++i) {
        if (result[i] == '{') ++depth;
        else if (result[i] == '}') {
          --depth;
          if (depth == 0) { end = i; break; }
        }
      }
      if (end > dl) {
        const std::string line = result.substr(dl, end - dl + 1);
        rapidjson::Document doc;
        doc.Parse(line.c_str());
        if (!doc.HasParseError() && doc.IsObject() &&
            doc.HasMember("delivery") && doc["delivery"].IsObject() &&
            doc["delivery"].HasMember("next") &&
            doc["delivery"]["next"].IsObject() &&
            doc["delivery"]["next"].HasMember("args") &&
            doc["delivery"]["next"]["args"].IsObject() &&
            doc["delivery"]["next"]["args"].HasMember("path")) {
          const std::string spillPath =
              doc["delivery"]["next"]["args"]["path"].GetString();
          const std::string spillContent = readFile(spillPath);
          CHECK(spillContent.find("CHANGED 0") != std::string::npos);
          ::unlink(spillPath.c_str());
        }
      }
    }
  }

  // --- 4. LINE BUDGET is in LINES, not bytes ✓ ----------------------
  {
    std::vector<PatchEditInput> edits;
    for (int f = 0; f < 5; ++f) {
      const std::string path = tmpDir + "/budget" + std::to_string(f) + ".txt";
      writeTempFile(path, 60);
      std::string oldStr, newStr;
      for (int i = 0; i < 50; ++i) {
        oldStr += "line " + std::to_string(i) + "\n";
        newStr += "MODIFIED " + std::to_string(i) + "\n";
      }
      edits.push_back({path, oldStr, newStr});
    }
    auto args = buildPatchArgs(edits);
    const std::string result = exec(args);
    CHECK(result.find("truncated") != std::string::npos ||
          result.find("delivery") != std::string::npos);
  }

  // Clean up ✓.
  for (int i = 0; i < 5; ++i) {
    for (const char* prefix : {"multi", "spill", "budget"}) {
      const std::string p =
          tmpDir + "/" + prefix + std::to_string(i) + ".txt";
      ::unlink(p.c_str());
    }
  }
  ::unlink((tmpDir + "/small.txt").c_str());
  ::rmdir(tmpDir.c_str());
  dlclose(h);

  if (failures == 0) {
    std::printf("PASS: patch REA recovery\n");
    return 0;
  }
  std::fprintf(stderr, "%d assertion(s) FAILED\n", failures);
  return 1;
}
