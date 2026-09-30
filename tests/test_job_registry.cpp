// Job registry tests — dsh packages/jobs port (plans/2026-09-22 #5).
// Worker-thread-only API driven SYNCHRONOUSLY: pump() is called by hand
// (the actor's pump loop does this in production). Real child processes
// (echo / sleep / sh -c) — no network, no TUI.

#include "tools/job_registry.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace nexus;

namespace {

// Pump until no live jobs remain (bounded — a hang fails the test, not
// the suite).
void pumpUntilIdle(JobRegistry& reg, int maxMs = 15000) {
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(maxMs);
  while (reg.pump() > 0) {
    assert(std::chrono::steady_clock::now() < deadline && "pump hang");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

std::vector<std::vector<std::string>> argv1(const std::string& bin,
                                            const std::string& a1 = "",
                                            const std::string& a2 = "") {
  std::vector<std::string> v{bin};
  if (!a1.empty()) v.push_back(a1);
  if (!a2.empty()) v.push_back(a2);
  return {v};
}

void test_start_read_settle() {
  JobRegistry reg;
  reg.setOwnerSession("s1");
  std::string err;
  JobId id = reg.startShellJob(argv1("echo", "hi"), "", err);
  assert(!id.empty() && id == "shell-1");

  std::vector<JobView> list;
  assert(reg.listJobs("s1", list) && list.size() == 1);
  assert(list[0].status == JobStatus::Running);

  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s1", id, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  assert(rd.job.detail == "exit code: 0");
  assert(rd.chunks.size() == 1 && rd.chunks[0].text == "hi\n");
  assert(rd.chunks[0].channel == JobChannel::Stdout);
  assert(!rd.lossy);
  // Second read: nothing new; consuming cursor advanced.
  JobRead rd2;
  assert(reg.readJob("s1", id, rd2, err));
  assert(rd2.chunks.empty());
  assert(rd2.job.status == JobStatus::Completed);
  // Settled jobs stay listed (dsh: record persists until teardown).
  assert(reg.listJobs("s1", list) && list.size() == 1);
}

void test_ids_and_owner_fence() {
  JobRegistry reg;
  reg.setOwnerSession("alice");
  std::string err;
  JobId a = reg.startShellJob(argv1("echo", "a"), "", err);
  JobId b = reg.startShellJob(argv1("echo", "b"), "", err);
  assert(a == "shell-1" && b == "shell-2" && "sequential ids");
  std::vector<JobView> bobList;
  assert(reg.listJobs("bob", bobList) && bobList.empty() &&
         "owner fence hides other sessions' jobs");
  JobRead rd;
  assert(!reg.readJob("bob", a, rd, err) &&
         err.find("another session") != std::string::npos);
  pumpUntilIdle(reg);
}

void test_exit_code_detail() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  JobId id = reg.startShellJob(
      {std::vector<std::string>{"sh", "-c", "exit 3"}}, "", err);
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  assert(rd.job.detail == "exit code: 3" && "non-zero is completed+detail");
}

void test_ring_lossy_and_spill() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  // ~1.3MB stdout >> 256KiB live ring cap.
  JobId id = reg.startShellJob(
      {std::vector<std::string>{"seq", "1", "200000"}}, "", err);
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.lossy && "cursor 0 < settled window -> lossy read, not error");
  assert(rd.job.status == JobStatus::Completed);
  assert(!rd.job.spillPaths.empty() &&
         "over-cap stream keeps its complete spill file");
  std::string spill = rd.job.spillPaths.front();
  std::ifstream f(spill, std::ios::binary);
  assert(f.good());
  std::string firstLine;
  std::getline(f, firstLine);
  assert(firstLine == "1" && "spill holds the complete stream from byte 0");
  std::remove(spill.c_str());  // scratch cleanup
}

void test_stderr_channel() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  JobId id = reg.startShellJob(
      {std::vector<std::string>{"sh", "-c", "echo out; echo err >&2"}}, "",
      err);
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  bool sawOut = false, sawErr = false;
  for (const auto& c : rd.chunks) {
    if (c.channel == JobChannel::Stdout && c.text == "out\n") sawOut = true;
    if (c.channel == JobChannel::Stderr && c.text == "err\n") sawErr = true;
  }
  assert(sawOut && sawErr && "streams are channel-tagged");
}

void test_kill_flow() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  JobId id = reg.startShellJob(argv1("sleep", "60"), "", err);
  assert(!id.empty());
  std::string res = reg.killJob("s", id, "too slow", err);
  assert(res == "requested");
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Killed);
  assert(rd.job.detail.find("too slow") != std::string::npos &&
         "kill reason merged into the status detail");
  // Second kill: already-finished.
  assert(reg.killJob("s", id, "", err) == "already-finished");
}

void test_staged_kill_escalates() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  // sh TRAPS TERM — only the KILL wave (after the 2s grace) stops it.
  JobId id = reg.startShellJob(
      {std::vector<std::string>{"sh", "-c", "trap '' TERM; sleep 30"}}, "",
      err);
  assert(!id.empty());
  assert(reg.killJob("s", id, "escalation test", err) == "requested");
  pumpUntilIdle(reg, 15000);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Killed &&
         "TERM-trapping child still settles via the KILL escalation");
}

void test_settle_notice_and_wait_suppression() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::vector<std::string> notices;
  reg.setSettleSink([&](const JobId& id, const std::string& line) {
    notices.push_back(id + " " + line);
  });

  // 1. UN-awaited settle fires the notice (dsh wakeup parity).
  std::string err;
  JobId a = reg.startShellJob(argv1("echo", "a"), "", err);
  pumpUntilIdle(reg);
  assert(notices.size() == 1 && notices[0].find(a) == 0 &&
          notices[0].find("completed") != std::string::npos);

  // 2. A settle inside readJobWait is 'awaited' — NO second notice.
  JobId b = reg.startShellJob(argv1("sleep", "1"), "", err);
  JobRead rd;
  assert(reg.readJobWait("s", b, 10000, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  pumpUntilIdle(reg);
  assert(notices.size() == 1 && "awaited settle must not double-notify");
}

void test_wait_timeout_keeps_running() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  JobId id = reg.startShellJob(argv1("sleep", "30"), "", err);
  JobRead rd;
  assert(reg.readJobWait("s", id, 200, rd, err) &&
         "timed-out wait is NOT an error");
  assert(rd.job.status == JobStatus::Running &&
         "[status: running] — the job stays alive");
  assert(reg.killJob("s", id, "cleanup", err) == "requested");
  pumpUntilIdle(reg);
}

void test_admission_cap() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  for (int i = 0; i < (int)JobRegistry::kMaxRunningPerOwner; ++i) {
    JobId id = reg.startShellJob(argv1("sleep", "30"), "", err);
    assert(!id.empty());
  }
  assert(reg.startShellJob(argv1("echo", "over"), "", err).empty() &&
         "admission cap refuses the 11th concurrent job");
  assert(err.find("too many") != std::string::npos);
  // Terminal jobs release capacity.
  reg.killAll();
  JobId ok = reg.startShellJob(argv1("echo", "fresh"), "", err);
  assert(!ok.empty() && "killAll frees admission capacity");
  pumpUntilIdle(reg);
}

void test_kill_all_teardown() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  reg.startShellJob(argv1("sleep", "60"), "", err);
  reg.startShellJob(
      {std::vector<std::string>{"sh", "-c", "trap '' TERM; sleep 60"}}, "",
      err);
  reg.killAll();
  std::vector<JobView> list;
  reg.listJobs("s", list);
  for (const auto& v : list)
    assert(v.status == JobStatus::Killed || v.status == JobStatus::Completed);
}

}  // namespace

int main() {
  test_start_read_settle();
  test_ids_and_owner_fence();
  test_exit_code_detail();
  test_ring_lossy_and_spill();
  test_stderr_channel();
  test_kill_flow();
  test_staged_kill_escalates();
  test_settle_notice_and_wait_suppression();
  test_wait_timeout_keeps_running();
  test_admission_cap();
  test_kill_all_teardown();
  std::printf("job_registry: all passed\n");
  return 0;
}
