// todo tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <filesystem>
#include <functional>
#include <optional>

#include <curl/curl.h>

#include "core/json_util.h"
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
class TodoTool {
public:
  std::string execute(const rapidjson::Value& args) {
    const std::string action = getString(args, "action", "list");
    const std::string item = getString(args, "item");

    if (action == "add") {
      if (item.empty()) return "Error: `item` required for add";
      // Re-adding an existing open task is a no-op (idempotent, like pkimi).
      bool exists = false;
      for (auto& [text, done] : items_)
        if (text == item && !done) { exists = true; break; }
      if (!exists) items_.push_back({item, false});
    } else if (action == "done" || action == "remove") {
      if (item.empty()) return "Error: `item` required for " + action;
      bool found = false;
      if (action == "done") {
        for (auto& [text, done] : items_)
          if (text == item && !done) { done = true; found = true; break; }
      } else {
        for (auto it = items_.begin(); it != items_.end(); ++it)
          if (it->first == item) { items_.erase(it); found = true; break; }
      }
      if (!found) return "Error: item not found: " + item +
                         " | current: " + execute(rapidjson::Value());
    } else if (action == "clear") {
      items_.clear();
    } else if (action != "list") {
      return "Error: unknown action '" + action + "'";
    }

    rapidjson::Document out;
    out.SetObject();
    auto& alloc = out.GetAllocator();
    rapidjson::Value arr(rapidjson::kArrayType);
    for (const auto& [text, done] : items_) {
      rapidjson::Value t(rapidjson::kObjectType);
      t.AddMember("text", makeString(text, alloc), alloc);
      t.AddMember("done", makeBool(done), alloc);
      arr.PushBack(t, alloc);
    }
    out.AddMember("todos", arr, alloc);
    return serializeJson(out);
  }

 private:
  std::vector<std::pair<std::string, bool>> items_;  // (text, done)
};

}  // namespace

// TodoTool is conversation-scoped (items_ survives calls): one static
// instance for the process, exactly like the old registered singleton.
TodoTool& todoInstance() {
  static TodoTool t;
  return t;
}
extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return todoInstance().execute(args);
}
