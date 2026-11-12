#ifndef NEXUS_SETTLE_ROUTE_H
#define NEXUS_SETTLE_ROUTE_H

/** @file settle_route.h
 *  @brief Where a settle notice (a background job, a background child) goes.
 *
 *  THE RULE (2026-11-11): a notice that arrives while a turn is LIVE steers
 *  INTO that turn — the model sees it at the next step boundary, before any
 *  prompt queued behind it. A queued turn may depend on the result, and a
 *  notice that waits for the turn to end arrives too late for it. An idle
 *  agent gets the notice as the next prompt (the mailbox), which is the
 *  pre-2026-11-11 behavior and still the right one when nothing is running.
 *
 *  The routing is a pure decision over two injected sinks, so it is testable
 *  without an agent, a model, or a network.
 *
 *  INTERIM TRANSPORT (until the dsh typed-event port lands): the notice
 *  rides as a USER-role message, because the request builder has no other
 *  channel for it yet. That is NOT its final type: in the ported log the
 *  notice is a `developer/message` event (the environment speaking, not the
 *  operator — see plans/2026-11-11-memory-system-redesign-spec.md), and the
 *  projection maps it to the provider's role from a per-provider knob. The
 *  routing rule below does not change with that port.
 */

#include <functional>
#include <string>

namespace nexus {

/** @brief Deliver a settle notice to its destination.
 *
 *  Exactly one sink is invoked: @p steer when @p turnLive is true (the
 *  notice joins the running turn), @p prompt otherwise (the notice becomes
 *  the next user prompt).
 *
 *  Worker-thread only: the settle sinks fire on the Agent worker, and both
 *  sinks are worker-side operations (the steer queue is mutex-guarded; the
 *  mailbox send is thread-safe).
 *
 *  @param turnLive  whether a turn is currently running.
 *  @param steer     the "join the live turn" sink.
 *  @param prompt    the "next prompt" sink.
 *  @param notice    the notice text (routed verbatim).
 */
inline void routeSettleNotice(
    bool turnLive, const std::function<void(const std::string&)>& steer,
    const std::function<void(const std::string&)>& prompt,
    const std::string& notice) {
  if (turnLive) {
    steer(notice);
  } else {
    prompt(notice);
  }
}

}  // namespace nexus

#endif  // NEXUS_SETTLE_ROUTE_H
