// Unit tests for src/core/cpu_probe.hpp — the render-path CPU probe.
//
// ONE binary, TWO CTest entries (tests/CMakeLists.txt sets the env per
// entry):
//   cpu_probe_off  — NEXUS_CPU_PROBE= (empty) -> the probe is DISABLED
//   cpu_probe_on   — NEXUS_CPU_PROBE=1       -> the probe is ENABLED
//
// The DISABLED contract is the important one: the probe sits in the hot
// render path (eight call sites), so "off" must mean NO work at all — no
// timestamp, no allocation, no record. The header's zero-cost claim is
// only real if the constructor short-circuits BEFORE the clock read; the
// work counter pins that (it moves exactly once per ACTIVE scope).
//
// Pure logic only: no network, no TUI, no rendering.
#include "core/cpu_probe.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

/// The env contract, spelled out once: the probe is ON when the variable
/// is set to a non-empty value other than "0". An EMPTY value (what the
/// OFF CTest entry sets) means OFF — exporting an empty variable must not
/// silently turn profiling on.
bool envSaysOn() {
  const char* raw = std::getenv("NEXUS_CPU_PROBE");
  if (!raw || raw[0] == '\0') return false;
  if (raw[0] == '0' && raw[1] == '\0') return false;
  return true;
}

}  // namespace

int main() {
  const bool on = envSaysOn();

  // The probe's own gate must agree with the env contract.
  assert(cpu_probe::enabled() == on);

  cpu_probe::stats().clear();
  const uint64_t before = cpu_probe::workCount();

  if (on) {
    // --- ENABLED -----------------------------------------------------------
    {
      cpu_probe::ScopeProbe p("formatAll");
    }
    {
      cpu_probe::ScopeProbe p("formatAll");
    }
    {
      cpu_probe::ScopeProbe p("fitPara_reply");
    }

    // One clock read per scope — the work the probe actually did.
    assert(cpu_probe::workCount() == before + 3);

    // The record: per-name totals, keyed by the scope's exact name.
    const auto& s = cpu_probe::stats();
    assert(s.size() == 2);
    assert(s.count("formatAll") == 1);
    assert(s.count("fitPara_reply") == 1);
    assert(s.at("formatAll").count == 2);
    assert(s.at("fitPara_reply").count == 1);

    // flushProbes() clears the accumulators (the per-turn summary).
    cpu_probe::flushProbes();
    assert(cpu_probe::stats().empty());

    // A GAUGE — a value sampled at flush time (NOT a timing). The part
    // count makes the per-call numbers interpretable: the transcript
    // walk's cost scales with the part count, so "300us per call" means
    // something different at 50 parts than at 1250.
    cpu_probe::setGauge("parts", 1250);
    assert(cpu_probe::gauge("parts") == 1250);
    cpu_probe::flushProbes();
    assert(cpu_probe::stats().empty());
    assert(cpu_probe::gauge("parts") == 0);  // sampled at flush time
  } else {
    // --- DISABLED ----------------------------------------------------------
    // A thousand scopes in the hot path must cost NOTHING: no clock read
    // (the work counter stays put), no map entry, no allocation.
    for (int i = 0; i < 1000; ++i) {
      cpu_probe::ScopeProbe p("formatAll");
    }
    assert(cpu_probe::workCount() == before);
    assert(cpu_probe::stats().empty());

    // The flush is a no-op too (nothing accumulated, nothing written).
    cpu_probe::flushProbes();
    assert(cpu_probe::stats().empty());

    // The gauge is a no-op too: no map entry, no allocation.
    cpu_probe::setGauge("parts", 1250);
    assert(cpu_probe::gauge("parts") == 0);
    assert(cpu_probe::gauges().empty());
  }

  std::printf("test_cpu_probe: %s mode OK\n", on ? "ENABLED" : "DISABLED");
  return 0;
}
