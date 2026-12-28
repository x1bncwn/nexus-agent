// Job registry tests — dsh packages/jobs port (plans/2026-09-22 #5).
// Worker-thread-only API driven SYNCHRONOUSLY: pump() is called by hand
// (the actor's pump loop does this in production). Real child processes
// (echo / sleep / sh -c) — no network, no TUI.

#include "tools/job_registry.h"
#include "tools/child_exit_fd.h"
#include "core/json_util.h"

#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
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
  std::vector<JobSettle> settles;
  reg.setSettleSink([&](const JobSettle& settle) {
    // THE STRUCTURED SETTLE (2026-11-13): the sink gets the DATA ✓ —
    // the status and the reason are fields ✓ (never parsed out of the
    // body's prose ✓).
    settles.push_back(settle);
    notices.push_back(settle.id + " " + nexus::formatJobSettleBody(settle));
  });

  // 1. UN-awaited settle fires the notice (dsh wakeup parity).
  std::string err;
  JobId a = reg.startShellJob(argv1("echo", "a"), "", err);
  pumpUntilIdle(reg);
  assert(notices.size() == 1 && notices[0].find(a) == 0 &&
          notices[0].find("completed") != std::string::npos);
  // The structured fields carry the same truth (the UI's row flip reads
  // them ✓ — it never parses the body ✓).
  assert(settles.size() == 1);
  assert(settles[0].id == a);
  assert(settles[0].status == JobStatus::Completed);
  assert(settles[0].detail.find("exit code: 0") != std::string::npos);
  assert(settles[0].outTail.find('a') != std::string::npos);

  // 2. A settle inside readJobWait is 'awaited' — NO second notice.
  JobId b = reg.startShellJob(argv1("sleep", "1"), "", err);
  JobRead rd;
  assert(reg.readJobWait("s", b, 10000, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  pumpUntilIdle(reg);
  assert(notices.size() == 1 && "awaited settle must not double-notify");

  // --- Output-surfacing contracts (2026-10-08 spec) ------------------------
  // 3. A ~4KB-output job settles with the LAST 2048 bytes inline and no
  //    truncation marker (under the live-retain cap: no spill).
  {
    JobRegistry reg2;
    reg2.setOwnerSession("s");
    std::vector<std::string> bodies;
    reg2.setSettleSink([&](const JobSettle& settle) {
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId c = reg2.startShellJob(
        argv1("sh", "-c", "seq 1 600 | tr '\n' 'x'"), "", err);
    (void)c;
    pumpUntilIdle(reg2);
    assert(bodies.size() == 1);
    // seq 1 600 joined with 'x' > 2048 bytes; the tail must be the last
    // 2048, and the marker must NOT appear (no spill under the cap).
    assert(bodies[0].find("status: completed") != std::string::npos);
    assert(bodies[0].find("output truncated") == std::string::npos);
    // No spill under the cap → NO delivery line ✓ (absence is the contract
    // — STRUCTURAL: no line of the body parses as a JSON object carrying
    // "delivery" ✓; no substring search ✓).
    {
      bool anyDelivery = false;
      std::stringstream bl(bodies[0]);
      std::string blLine;
      while (std::getline(bl, blLine)) {
        rapidjson::Document dj;
        if (!parseJson(blLine, dj) || !dj.IsObject() ||
            !dj.HasMember("delivery"))
          continue;
        anyDelivery = true;
        break;
      }
      assert(!anyDelivery && "an under-cap notice carries no delivery line");
    }
    assert(bodies[0].size() > 2048);  // status line + 2048-byte tail
    // The tail ends with the stream's true end (the last output bytes).
    std::string all;
    for (int i = 1; i <= 600; ++i) all += std::to_string(i) + "x";
    assert(all.size() > 2048);
    const std::string expectedTail = all.substr(all.size() - 2048);
    assert(bodies[0].find(expectedTail) != std::string::npos &&
            "notice carries the LAST 2048 bytes verbatim");
  }

  // 4. A >256KiB-output job settles with the truncation marker + a real
  //    spill path in-band (the file exists).
  {
    JobRegistry reg3;
    reg3.setOwnerSession("s");
    std::vector<std::string> bodies;
    reg3.setSettleSink([&](const JobSettle& settle) {
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId d = reg3.startShellJob(
        argv1("sh", "-c", "seq 1 60000 | tr '\n' 'x'"), "", err);
    (void)d;
    pumpUntilIdle(reg3);
    assert(bodies.size() == 1);
    assert(bodies[0].find("output truncated; full output: ") !=
            std::string::npos);
    // Extract the spill path and verify the file exists.
    std::size_t p = bodies[0].find("full output: ") +
                    std::string("full output: ").size();
    std::size_t e = bodies[0].find(']', p);
    if (e == std::string::npos) e = bodies[0].find('\n', p);
    if (e == std::string::npos) e = bodies[0].size();
    std::string spill = bodies[0].substr(p, e - p);
    std::ifstream sf(spill, std::ios::binary);
    assert(sf.good() && "spill file exists");
    // REA recovery (Task 5): the executable paging line ✓ — STRUCTURAL
    // reads only (the operator's absolute rule ✓): every line is PARSED;
    // the one carrying "delivery" is read member-by-member, and its path
    // is compared to the extracted spill path by EXACT equality ✓ — no
    // substring search anywhere ✓.
    {
      bool found = false;
      std::stringstream bl(bodies[0]);
      std::string blLine;
      while (std::getline(bl, blLine)) {
        rapidjson::Document dj;
        if (!parseJson(blLine, dj) || !dj.IsObject() ||
            !dj.HasMember("delivery"))
          continue;
        found = true;
        const rapidjson::Value& dv = dj["delivery"];
        assert(dv.IsObject() && dv.HasMember("next"));
        const rapidjson::Value& next = dv["next"];
        assert(next.IsObject() && next.HasMember("tool"));
        assert(std::string(next["tool"].GetString(),
                           next["tool"].GetStringLength()) == "read_file");
        assert(next.HasMember("args") && next["args"].IsObject());
        const rapidjson::Value& args = next["args"];
        assert(args.HasMember("path") && args["path"].IsString());
        assert(std::string(args["path"].GetString(),
                           args["path"].GetStringLength()) == spill);
        assert(args.HasMember("offset_line") && args["offset_line"].IsInt() &&
               args["offset_line"].GetInt() == 1);
        assert(args.HasMember("limit") && args["limit"].IsInt() &&
               args["limit"].GetInt() == 1000);
        break;
      }
      assert(found && "the overflowed notice carries the delivery line");
    }
  }

  // 4b. (review) A stderr-only failure surfaces the stderr tail in the
  // notice — the reason a job failed must ride inline (gates error on
  // stderr; a stdout-only tail would hide it).
  {
    JobRegistry reg5;
    reg5.setOwnerSession("s");
    std::vector<std::string> bodies;
    reg5.setSettleSink([&](const JobSettle& settle) {
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId g = reg5.startShellJob(
        argv1("sh", "-c", "echo boom-stderr >&2; exit 3"), "", err);
    (void)g;
    pumpUntilIdle(reg5);
    assert(bodies.size() == 1);
    // Registry semantics: nonzero exit = Completed with the code in the
    // detail (Failed = killed-by-signal) — the probe is the STDERR text.
    assert(bodies[0].find("status: completed") != std::string::npos);
    assert(bodies[0].find("exit code: 3") != std::string::npos);
    assert(bodies[0].find("boom-stderr") != std::string::npos &&
            "stderr tail rides the notice");
  }

  // 5. A killed job settles with status + detail + the same tail shape.
  {
    JobRegistry reg4;
    reg4.setOwnerSession("s");
    std::vector<std::string> bodies;
    reg4.setSettleSink([&](const JobSettle& settle) {
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId f = reg4.startShellJob(argv1("sleep", "30"), "", err);
    reg4.killJob("s", f, "test", err);
    pumpUntilIdle(reg4);
    assert(bodies.size() == 1);
    assert(bodies[0].find("status: killed") != std::string::npos);
    assert(bodies[0].find("test") != std::string::npos);
  }
  // 6. I3 (2026-12-12) — THE BINARY SETTLE NOTICE: a job whose STDOUT is
  //    binary (7 C0 control bytes ✓ — the ELF-header class ✓) must not
  //    ship those bytes to the model ✓ (the 422 of 2026-12-11 ✓) — the
  //    notice carries the honest marker ✓ while the EXIT STATUS ✓ and the
  //    STDERR text ✓ survive ✓ (the notice stays readable ✓).
  {
    JobRegistry reg6;
    reg6.setOwnerSession("s");
    std::vector<std::string> bodies;
    reg6.setSettleSink([&](const JobSettle& settle) {
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId h = reg6.startShellJob(
        {std::vector<std::string>{"sh", "-c",
                                  "printf '\\001\\001\\001\\001\\001\\001\\001';"
                                  " echo notice-stderr >&2; exit 3"}},
        "", err);
    (void)h;
    pumpUntilIdle(reg6);
    assert(bodies.size() == 1);
    // The binary tail becomes the honest marker ✓.
    assert(bodies[0].find("[binary output omitted") != std::string::npos &&
           "the binary tail is gated");
    // The RAW control bytes never ride the notice ✓.
    assert(bodies[0].find('\001') == std::string::npos &&
           "the raw control bytes never reach the model");
    // The exit status survives ✓ (the outcome is still readable ✓).
    assert(bodies[0].find("status: completed") != std::string::npos);
    assert(bodies[0].find("exit code: 3") != std::string::npos);
    // The stderr text survives ✓ (the reason is still inline ✓).
    assert(bodies[0].find("notice-stderr") != std::string::npos &&
           "the stderr tail rides the notice");
  }
  // 6b. A LEGITIMATE UTF-8 stderr tail must SURVIVE the byte slice ✓ (the
  //     2026-12-12 review's MINOR ✓): the last-1024-byte slice can start
  //     MID-GLYPH ✓ — the slice is then invalid UTF-8 ✓ and the binary
  //     gate would replace the WHOLE tail with the omission marker ✓ (a
  //     false positive ✓). Fixture: 1200 stderr bytes ✓ — 175 'a', a
  //     3-byte € at offsets 175..177 (the slice starts at 176 — its second
  //     byte), then 1022 'b'. The boundary trim drops the two orphaned
  //     continuation bytes ✓ and the 'b' run rides the notice ✓.
  {
    JobRegistry reg7;
    reg7.setOwnerSession("s");
    std::vector<JobSettle> settles7;
    reg7.setSettleSink([&](const JobSettle& settle) {
      settles7.push_back(settle);
    });
    JobId k = reg7.startShellJob(
        {std::vector<std::string>{
            "sh", "-c",
            "{ printf 'a%.0s' $(seq 1 175); printf '\\342\\202\\254'; "
            "printf 'b%.0s' $(seq 1 1022); } >&2"}},
        "", err);
    (void)k;
    pumpUntilIdle(reg7);
    assert(settles7.size() == 1);
    const std::string expected(1022, 'b');
    assert(settles7[0].errTail == expected &&
           "the text tail survives the glyph-split slice");
    assert(settles7[0].errTail.find("[binary output omitted") ==
           std::string::npos);
  }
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

// The job's capture pipes reach EOF a moment BEFORE the child becomes
// reapable (the child's fds close in exit_files(), the zombie appears a
// moment later). The actor's single wait multiplexes the registry's fds, so
// the registry MUST expose a CHILD-EXIT notification fd — otherwise the job
// has no fd left to wake the wait on and the settle notice can be delayed
// by the whole wait budget (2026-11-15).
//
// The check is behavioural: after the pipes EOF, the wait set must still
// hold an fd that becomes READABLE when the child exits.
void test_exit_notification_fd() {
  // pidfd needs Linux >= 5.3; on an older kernel there is no exit
  // notification and the case does not apply.
  pid_t probe = fork();
  if (probe == 0) _exit(0);
  const int probeFd = nexus::openChildExitFd(probe);
  int pst = 0;
  waitpid(probe, &pst, 0);
  if (probeFd < 0) return;
  close(probeFd);

  JobRegistry reg;
  reg.setOwnerSession("s1");
  std::string err;
  // The child closes stdout+stderr at once and exits a moment later.
  JobId id = reg.startShellJob(
      argv1("sh", "-c", "exec 1>&- 2>&-; sleep 0.3; exit 0"), "", err);
  assert(!id.empty());

  // Pump until the capture pipes have EOF'd and been closed.
  std::vector<int> fds;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  for (;;) {
    reg.pump();
    fds.clear();
    reg.collectWaitFds(fds);
    if (fds.size() == 1) break;  // only the exit notification is left
    assert(std::chrono::steady_clock::now() < deadline && "pipes never EOF");
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  // The exit notification must become readable when the child exits.
  struct pollfd pfd{fds[0], POLLIN, 0};
  const int pret = poll(&pfd, 1, 1500);
  assert(pret == 1 && "the exit notification must fire when the child exits");

  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s1", id, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  assert(rd.job.detail == "exit code: 0");
}

// SEQUENCE (&&) background jobs (the operator's 2026-12-23 "can't run bg
// sequence"): the stages run ONE AT A TIME — stage N+1 only after stage N
// exits 0; the run stops at the first failure. Real child processes, driven
// synchronously by pumpUntilIdle (the actor's pump loop does this in prod).
void test_sequence_job_runs_stages_in_order() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  JobId id = reg.startSequenceJob(
      {{std::vector<std::string>{"echo", "a"}},
       std::vector<std::string>{"echo", "b"}},
      "", err);
  assert(!id.empty() && "the sequence job starts");
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  assert(rd.job.detail == "exit code: 0");
  std::string out;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) out += c.text;
  assert(out.find("a") != std::string::npos &&
         out.find("b") != std::string::npos && "both stages ran");
  assert(out.find("a") < out.find("b") && "&& is sequential: a before b");
}

void test_sequence_job_stops_at_first_failure() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  // echo a && false && echo c — stage 2 fails; stage 3 must NOT run.
  JobId id = reg.startSequenceJob(
      {{std::vector<std::string>{"echo", "a"}},
       std::vector<std::string>{"false"},
       std::vector<std::string>{"echo", "c"}},
      "", err);
  assert(!id.empty());
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  // The failing stage's exit code rides the detail (&& stops at the failure).
  assert(rd.job.detail.find("exit code: 1") != std::string::npos &&
         "the failing stage's exit code");
  std::string out;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) out += c.text;
  assert(out.find("a") != std::string::npos && "stage 1 ran");
  assert(out.find("c") == std::string::npos &&
         "stage 3 never ran (&& stopped at the failure)");
}

void test_sequence_job_kill() {
  JobRegistry reg;
  reg.setOwnerSession("s");
  std::string err;
  // A long first stage — kill it mid-run; the second stage never runs.
  JobId id = reg.startSequenceJob(
      {{std::vector<std::string>{"sleep", "30"}},
       std::vector<std::string>{"echo", "never"}},
      "", err);
  assert(!id.empty());
  assert(reg.killJob("s", id, "test kill", err) == "requested");
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Killed);
  std::string out;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) out += c.text;
  assert(out.find("never") == std::string::npos &&
         "the second stage never ran (killed mid-first)");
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
  test_exit_notification_fd();
  test_sequence_job_runs_stages_in_order();
  test_sequence_job_stops_at_first_failure();
  test_sequence_job_kill();
  std::printf("job_registry: all passed\n");
  return 0;
}
