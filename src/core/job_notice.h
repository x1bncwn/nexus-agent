#ifndef NEXUS_JOB_NOTICE_H
#define NEXUS_JOB_NOTICE_H

/** @file job_notice.h
 *  @brief The BACKGROUND JOB's structured notices: the launch envelope's
 *         job id, and the settled row's line.
 *
 *  The job's lifecycle is carried as DATA end to end ✓ — never as text
 *  that a consumer has to match:
 *
 *    - the shell tool's background launch returns the STRUCTURED envelope
 *      `{"background":true,"job_id":"shell-1",...}` ✓;
 *    - the engine reads the id out of that envelope (parsed ✓) and puts it
 *      on the tool event ✓;
 *    - the UI keys the launch row by that id ✓;
 *    - the registry's settle carries the STRUCTURED status ✓, and the
 *      transcript flips the row whose id matches ✓.
 *
 *  Nothing in this path matches a message's prose ✓ (the 2026-11-13
 *  ruling: no string matching in the event path ✓).
 */

#include <json/json.h>

#include <sstream>
#include <string>

namespace nexus {

/// The BACKGROUND JOB's id from a tool's structured result envelope
/// (`{"background":true,"job_id":"shell-1"}` ✓).
///
/// Returns "" when the result is not the background-launch envelope ✓ —
/// including when the envelope has no `job_id` ✓ (a malformed tool
/// result must never invent an id ✓).
inline std::string backgroundJobIdOf(const std::string& toolResult) {
  Json::Value r;
  Json::CharReaderBuilder rb;
  std::istringstream is(toolResult);
  if (!Json::parseFromStream(rb, is, &r, nullptr) || !r.isObject()) return "";
  if (!r.get("background", false).asBool()) return "";
  if (!r.isMember("job_id") || !r["job_id"].isString()) return "";
  return r["job_id"].asString();
}

/// The settled row's line: "background job shell-1 — completed (exit code:
/// 0)" ✓ — the completion stays attached to its OWN job ✓.
inline std::string jobSettledLine(const std::string& id,
                                  const std::string& status,
                                  const std::string& detail) {
  std::string line = "background job " + id + " — " + status;
  if (!detail.empty()) line += " (" + detail + ")";
  return line;
}

}  // namespace nexus

#endif  // NEXUS_JOB_NOTICE_H
