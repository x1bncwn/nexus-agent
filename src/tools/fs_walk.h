#ifndef NEXUS_FS_WALK_H
#define NEXUS_FS_WALK_H

// Shared recursive file walker (glob + grep plugins). Skips VCS metadata
// and build dirs — noise for both tools. Bounded depth (12) so pathological
// trees cannot run away.

#include <filesystem>
#include <functional>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

inline std::vector<fs::path> walkFiles(const fs::path& root, int depthCap = 12) {
  std::vector<fs::path> out;
  std::error_code ec;
  if (!fs::exists(root, ec)) return out;
  if (fs::is_regular_file(root, ec)) { out.push_back(root); return out; }
  std::function<void(const fs::path&, int)> walk =
      [&](const fs::path& dir, int depth) {
        if (depth > depthCap) return;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
          if (ec) return;
          // Skip VCS metadata + build dirs — noise for both tools.
          const std::string fn = e.path().filename().string();
          if (fn == ".git" || fn == "node_modules" || fn == "build") continue;
          if (e.is_directory(ec)) walk(e.path(), depth + 1);
          else if (e.is_regular_file(ec)) out.push_back(e.path());
        }
      };
  walk(root, 0);
  return out;
}

#endif  // NEXUS_FS_WALK_H
