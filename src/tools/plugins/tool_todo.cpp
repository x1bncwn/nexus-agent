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

#include <json/json.h>
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
class TodoTool {
public:
  std::string execute(const Json::Value& args) {
    const std::string action =
        args.isMember("action") && args["action"].isString()
            ? args["action"].asString() : "list";
    const std::string item =
        args.isMember("item") && args["item"].isString()
            ? args["item"].asString() : "";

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
                         " | current: " + execute(Json::Value{});
    } else if (action == "clear") {
      items_.clear();
    } else if (action != "list") {
      return "Error: unknown action '" + action + "'";
    }

    Json::Value out(Json::objectValue);
    Json::Value arr(Json::arrayValue);
    for (const auto& [text, done] : items_) {
      Json::Value t;
      t["text"] = text;
      t["done"] = done;
      arr.append(t);
    }
    out["todos"] = arr;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, out);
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
extern "C" std::string tool_execute(const Json::Value& args) {
  return todoInstance().execute(args);
}
