// Job registry tests — dsh packages/jobs port (plans/2026-09-22 #5).
// Worker-thread-only API driven SYNCHRONOUSLY: pump() is called by hand
// (the actor's pump loop does this in production). Real child processes
// (echo / sleep / sh -c) — no network, no TUI.

#include "tools/job_registry.h"
#include "tools/child_exit_fd.h"
#include "core/json_util.h"
#include "core/tool_output.h"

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
  assert(!id.empty());

  std::vector<JobView> list;
  assert(reg.listJobs("s1", list) && list.size() == 1);
  assert(list[0].status == JobStatus::Running);

  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s1", id, rd, err));
  assert(rd.job.status == JobStatus::Completed);
  // Typed facts ✓: the reason's PRESENCE (the wording is the product's,
  // never a pin ✓ — the status ENUM above carries the outcome ✓).
  assert(!rd.job.detail.empty());
  assert(rd.chunks.size() == 1 && rd.chunks[0].text.size() == 3);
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
  // Typed facts only (the governing rule ✓): the ids are non-empty —
  // their literal values are never pinned ✓.
  assert(!a.empty() && !b.empty() && "both jobs started");
  std::vector<JobView> bobList;
  assert(reg.listJobs("bob", bobList) && bobList.empty() &&
         "owner fence hides other sessions' jobs");
  JobRead rd;
  // The fence is the RETURN VALUE (bool ✓) — the error message is the
  // product's for humans; it is never asserted (the governing rule ✓).
  assert(!reg.readJob("bob", a, rd, err));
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
  assert(!rd.job.detail.empty() && "non-zero is completed+detail");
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
  // Typed facts ✓: the first line is ONE byte (seq's "1" ✓ numeric — the
  // content itself is never pinned ✓) and the file holds the FULL stream
  // (>> the 256KiB live cap ✓ numeric — "complete from byte 0" ✓).
  // FIXTURE-INPUT FIDELITY ✓ (the policy addition): seq starts at 1 —
  // the first line IS the fixture's first number ✓ runtime-vs-runtime,
  // no literal pin ✓ ("the complete stream from byte 0" ✓).
  assert(firstLine == std::to_string(1) &&
         "spill holds the complete stream from byte 0");
  f.seekg(0, std::ios::end);
  assert(f.tellg() > 256 * 1024 && "the spill file is the full stream");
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
    // FIXTURE-INPUT FIDELITY ✓ (the policy addition): the fixture's echo
    // arguments ARE the expected chunk texts ✓ runtime-vs-runtime, no
    // product-wording pin ✓ — the channel ENUM discriminates ✓.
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
  // The kill is accepted — a non-empty answer ✓ (the wording is the
  // product's, never a pin ✓).
  assert(!res.empty());
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Killed);
  // Typed facts only (the governing rule ✓): the status ENUM + the
  // reason's PRESENCE + the finish timestamp — the wording is the
  // product's, never a pin ✓.
  assert(!rd.job.detail.empty() &&
         "kill reason merged into the status detail");
  assert(rd.job.finishedAtMs > 0);
  // Second kill: already-finished.
  // The second kill is ANSWERED (non-empty ✓) and the job's state is
  // UNCHANGED — the status enum above still holds ✓.
  assert(!reg.killJob("s", id, "", err).empty());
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
  assert(!reg.killJob("s", id, "escalation test", err).empty());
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

  // The body's LINE COUNT (numeric ✓ — parsed via getline, never matched):
  // the formatter's shape contract without a single text pin ✓.
  auto bodyLines = [](const std::string& body) {
    std::stringstream ss(body);
    std::string line;
    int n = 0;
    while (std::getline(ss, line)) ++n;
    return n;
  };

  // 1. UN-awaited settle fires the notice (dsh wakeup parity).
  std::string err;
  JobId a = reg.startShellJob(argv1("echo", "a"), "", err);
  pumpUntilIdle(reg);
  // TYPED assertions only (the governing rule ✓): the notice COUNT, the
  // status ENUM, the tails' SIZES (echo a → 2 bytes ✓ numeric), the empty
  // spill/err facts. The body is the formatter's rendering — pinned by
  // LINE COUNTS (numeric ✓), never by text ✓.
  assert(notices.size() == 1);
  assert(settles.size() == 1);
  assert(settles[0].status == JobStatus::Completed);
  assert(!settles[0].detail.empty());
  assert(settles[0].outTail.size() == 2 && "echo a's bytes ride the tail");
  assert(settles[0].spillPath.empty());
  assert(settles[0].errTail.empty());
  assert(bodyLines(nexus::formatJobSettleBody(settles[0])) == 2);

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
    std::vector<JobSettle> settles2;
    reg2.setSettleSink([&](const JobSettle& settle) {
      settles2.push_back(settle);
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId c = reg2.startShellJob(
        argv1("sh", "-c", "seq 1 600 | tr '\n' 'x'"), "", err);
    (void)c;
    pumpUntilIdle(reg2);
    assert(bodies.size() == 1 && settles2.size() == 1);
    // TYPED facts ✓: status ENUM, reason PRESENCE, NO spill (empty ✓),
    // the tail's SIZE is exactly the 2048-byte window ✓ numeric, no
    // stderr ✓. The body's SHAPE = status line + tail = 2 lines ✓ (the
    // tr-joined stream carries no newline ✓ — numeric shape, no pins ✓).
    assert(settles2[0].status == JobStatus::Completed);
    assert(!settles2[0].detail.empty());
    assert(settles2[0].spillPath.empty() && "no spill under the cap");
    assert(settles2[0].outTail.size() == 2048 &&
           "the tail is exactly the 2048-byte window");
    assert(settles2[0].errTail.empty());
    assert(bodyLines(bodies[0]) == 2);
  }

  // 4. A >256KiB-output job settles with the truncation marker + a real
  //    spill path in-band (the file exists).
  {
    JobRegistry reg3;
    reg3.setOwnerSession("s");
    std::vector<std::string> bodies;
    std::vector<JobSettle> settles3;
    reg3.setSettleSink([&](const JobSettle& settle) {
      settles3.push_back(settle);
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId d = reg3.startShellJob(
        argv1("sh", "-c", "seq 1 60000 | tr '\n' 'x'"), "", err);
    (void)d;
    pumpUntilIdle(reg3);
    assert(bodies.size() == 1 && settles3.size() == 1);
    // TYPED facts ✓: the spill path is a STRUCT field (never dug out of
    // the body text ✓) — non-empty + the file EXISTS + the file holds
    // more than the live cap (numeric ✓).
    assert(settles3[0].status == JobStatus::Completed);
    assert(!settles3[0].detail.empty());
    assert(!settles3[0].spillPath.empty() && "the overflow spilled");
    std::ifstream sf(settles3[0].spillPath, std::ios::binary);
    assert(sf.good() && "spill file exists");
    sf.seekg(0, std::ios::end);
    assert(sf.tellg() > 256 * 1024 && "the spill holds the full stream");
    if (settles3[0].outTail.size() != 2048)
      std::printf("DIAG case4: outTail.size()=%zu errTail.size()=%zu "
                  "status=%d spillEmpty=%d\n",
                  settles3[0].outTail.size(), settles3[0].errTail.size(),
                  static_cast<int>(settles3[0].status),
                  settles3[0].spillPath.empty() ? 1 : 0);
    assert(settles3[0].outTail.size() == 2048 &&
           "the settled tail is the retained ring's last 2048 bytes");
    // The body's SHAPE ✓: status + marker + delivery line + tail = 4
    // lines ✓ numeric (the marker + the paging line ride iff the struct
    // carries the spill ✓ — the shape contract without text pins ✓).
    assert(bodyLines(bodies[0]) == 4);
  }

  // 4b. (review) A stderr-only failure surfaces the stderr tail in the
  // notice — the reason a job failed must ride inline (gates error on
  // stderr; a stdout-only tail would hide it).
  {
    JobRegistry reg5;
    reg5.setOwnerSession("s");
    std::vector<std::string> bodies;
    std::vector<JobSettle> settles5;
    reg5.setSettleSink([&](const JobSettle& settle) {
      settles5.push_back(settle);
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId g = reg5.startShellJob(
        argv1("sh", "-c", "echo boom-stderr >&2; exit 3"), "", err);
    (void)g;
    pumpUntilIdle(reg5);
    assert(bodies.size() == 1 && settles5.size() == 1);
    // TYPED facts ✓: nonzero exit = Completed-with-detail (ENUM +
    // presence ✓), the stderr tail's SIZE is exact ("boom-stderr\n" =
    // 12 ✓ numeric), stdout empty ✓. The body's SHAPE = status + the
    // stderr section = 4 lines ✓ (the empty stdout tail leaves the
    // section's leading blank line ✓).
    assert(settles5[0].status == JobStatus::Completed);
    assert(!settles5[0].detail.empty());
    assert(settles5[0].errTail.size() == 12);
    assert(settles5[0].outTail.empty());
    assert(bodyLines(bodies[0]) == 4);
  }

  // 5. A killed job settles with status + detail + the same tail shape.
  {
    JobRegistry reg4;
    reg4.setOwnerSession("s");
    std::vector<std::string> bodies;
    std::vector<JobSettle> settles4;
    reg4.setSettleSink([&](const JobSettle& settle) {
      settles4.push_back(settle);
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId f = reg4.startShellJob(argv1("sleep", "30"), "", err);
    reg4.killJob("s", f, "test", err);
    pumpUntilIdle(reg4);
    assert(bodies.size() == 1 && settles4.size() == 1);
    // TYPED facts ✓: the Killed ENUM + the reason's presence ✓. The
    // body = ONE status line (sleep's stdout is empty ✓) — numeric ✓.
    assert(settles4[0].status == JobStatus::Killed);
    assert(!settles4[0].detail.empty());
    assert(settles4[0].outTail.empty());
    assert(bodyLines(bodies[0]) == 1);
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
    std::vector<JobSettle> settles6;
    reg6.setSettleSink([&](const JobSettle& settle) {
      settles6.push_back(settle);
      bodies.push_back(nexus::formatJobSettleBody(settle));
    });
    JobId h = reg6.startShellJob(
        {std::vector<std::string>{"sh", "-c",
                                  "printf '\\001\\001\\001\\001\\001\\001\\001';"
                                  " echo notice-stderr >&2; exit 3"}},
        "", err);
    (void)h;
    pumpUntilIdle(reg6);
    assert(bodies.size() == 1 && settles6.size() == 1);
    // TYPED facts ✓: the binary tail became the gate's marker — its
    // SIZE equals the product gate's own output size ✓ numeric (the raw
    // 7 bytes cannot survive: a different size ✓) and the tail is valid
    // UTF-8 ✓ (the 422 class cannot ride ✓). The stderr tail's SIZE is
    // exact ("notice-stderr\n" = 14 ✓).
    const std::string raw(7, '\001');
    assert(settles6[0].status == JobStatus::Completed);
    assert(!settles6[0].detail.empty());
    assert(settles6[0].outTail.size() ==
           nexus::textOnlyOrBinaryMarker(raw).size() &&
           "the binary tail is gated");
    assert(nexus::tool_output_detail::isValidUtf8(settles6[0].outTail) &&
           "the gated tail is text-safe");
    assert(settles6[0].errTail.size() == 14);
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
    // TYPED facts ✓: the tail's SIZE is exact — the 1022-byte run
    // survived the glyph-split slice ✓ — and it is VALID UTF-8 ✓ (the
    // false-positive marker replacement is excluded by the size alone:
    // the marker is a different length ✓).
    assert(settles7[0].errTail.size() == 1022);
    assert(nexus::tool_output_detail::isValidUtf8(settles7[0].errTail) &&
           "the text tail survives the glyph-split slice");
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
  assert(!reg.killJob("s", id, "cleanup", err).empty());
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
  // The refusal is the RETURN VALUE (empty id ✓) — the message is the
  // product's for humans; never asserted ✓.
  assert(reg.startShellJob(argv1("echo", "over"), "", err).empty() &&
         "admission cap refuses the 11th concurrent job");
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
  // Typed facts ✓: the reason's PRESENCE (the wording is the product's,
  // never a pin ✓ — the status ENUM above carries the outcome ✓).
  assert(!rd.job.detail.empty());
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
  // Typed facts ✓: the reason's PRESENCE (the wording is the product's,
  // never a pin ✓ — the status ENUM above carries the outcome ✓).
  assert(!rd.job.detail.empty());
  // TYPED facts ✓: two stdout chunks (both stages ran ✓), each one echo
  // line (2 bytes ✓), with strictly increasing ring offsets — the &&
  // ordering proof is NUMERIC (stage 1's bytes precede stage 2's ✓), no
  // text pins ✓.
  std::vector<const nexus::JobChunk*> stdoutChunks;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) stdoutChunks.push_back(&c);
  assert(stdoutChunks.size() == 2 && "both stages ran");
  assert(stdoutChunks[0]->at < stdoutChunks[1]->at &&
         "&& is sequential: stage 1's bytes precede stage 2's");
  assert(stdoutChunks[0]->text.size() == 2 &&
         stdoutChunks[1]->text.size() == 2);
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
  // TYPED facts ✓: the reason's PRESENCE (the exit code itself is not a
  // typed field — the wording is the product's ✓); stage 3's absence is
  // proven by the chunk count ALONE — exactly ONE stdout chunk (stage 1
  // ran ✓, stage 3 never did ✓ numeric, no text pins ✓).
  assert(!rd.job.detail.empty() && "the failing stage's reason rides");
  std::vector<const nexus::JobChunk*> stdoutChunks;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) stdoutChunks.push_back(&c);
  assert(stdoutChunks.size() == 1 && "stage 1 ran; stage 3 never ran");
  assert(stdoutChunks[0]->text.size() == 2);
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
  assert(!reg.killJob("s", id, "test kill", err).empty());
  pumpUntilIdle(reg);
  JobRead rd;
  assert(reg.readJob("s", id, rd, err));
  assert(rd.job.status == JobStatus::Killed);
  // TYPED facts ✓: ZERO stdout chunks — stage 1 (sleep) produced nothing
  // and stage 2 never ran ✓ (numeric, no text pins ✓).
  int stdoutChunks = 0;
  for (const auto& c : rd.chunks)
    if (c.channel == JobChannel::Stdout) ++stdoutChunks;
  assert(stdoutChunks == 0 &&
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
