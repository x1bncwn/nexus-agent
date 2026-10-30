# ghidra reference notes (2026-10-29)

Proven designs in ~/claude/ghidra (upstream NSA Ghidra) that nexus-agent
should port. Ghidra is NOT an agent: a Java 25 + C++11 reverse-engineering
suite (20.6k files, ~3.2M LOC Java). Its value to us is systems engineering:
scheduling, event marshalling, incremental parsing, bounded buffers, PTY
process handling, and LSH retrieval. File paths are ghidra-relative. Keep
current — this is the durable record, not a chat summary.

## Do not go looking for these again (documented negatives)

- No LLM/agent code (`ollama|openai|anthropic|llm` → 0 hits).
- No IRC/chat layer (0 hits). No slash-command system (only Swing actions
  and a Console tab with no history or completion). No transcript lanes
  (`*Lane*.java` → 0 files).
- Do NOT port: Swing/Docking UI, the RMI/protobuf debugger stack, SLEIGH,
  BSim/PostgreSQL, Z3, the FIDB databases. Dead weight for a terminal agent.

## Priority-gated, coalescing task scheduler — PORT TARGET

The analyzer pipeline accumulates change notifications into add/remove
address sets, swaps them out atomically, and schedules the analyzer ONCE
with the union of the deltas. An interactive request can preempt queued
background work through a priority gate.

- Ghidra/Features/Base/src/main/java/ghidra/app/plugin/core/analysis/
  AnalysisScheduler.java:65-72 (schedule only when a delta exists) and
  :171-194 (run with the saved union).
- AnalysisTaskList.java:35-49, 65-74: deterministic priority ordering with
  a NAME tie-break (reproducible wave order) + O(log n) insert.
- AutoAnalysisManager.java:797-808: `getNextTask(limitPriority, monitor)` —
  the priority gate that lets foreground work return before background work
  finishes.

nexus-agent: src/tools/subagent.cpp runParallel waves are strictly FIFO. The
portable rules: (a) coalesce identical pending work into one batch, (b) a
priority gate so an interactive request preempts queued subagent waves, (c)
a deterministic tie-break so wave order is testable. ~150 LOC, pure logic,
fits our CTest rules.

## Timer-coalesced, listener-snapshotted event queue — PORT TARGET

Ghidra/Framework/Project/src/main/java/ghidra/framework/data/
DomainObjectChangeSupport.java:63-72 (a repeating timer coalesces records)
and :139-180 (flush: snapshot the listener set at enqueue time, deliver one
batched event to the UI thread); :245-285 (the listener snapshot that keeps
late subscribers correct).

nexus-agent: our AgentEvent → cpptui::App::post path posts ONE UI task per
token. Batching the ReplyChunk/TextChunk/ReasonChunk stream into one post
per tick (with a forced flush at turn boundaries) would cut UI-thread post
volume by orders of magnitude while keeping the stream live. Must not touch
the curl-multi wait loop's contract.

## Resumable VT state machine + bounded scrollback — PORT TARGET (scoped)

- Ghidra/Features/Base/.../terminal/vt/VtParser.java:139-176: the parse
  state is an INSTANCE FIELD, so a partial escape sequence split across two
  reads is handled. (Our SSE adapter needs the same discipline.)
- VtBuffer.java:38-53: 10,000-line bounded scrollback deque + a fixed
  grid + per-cell attributes (VtLine.java:22-26: cellAttrs[] with null =
  default).
- Framework/Pty/ (~9.7k LOC): a real PTY with a session leader.

nexus-agent: our shell tool dumps raw bytes and truncates with a ring
buffer. A focused port (SGR + cursor + bounded scrollback ≈ 500-1800 LOC)
would give ANSI-aware, bounded, searchable output. The PTY upgrade (idea
below) is the sibling piece.

## PTY + session leader — OPTIONAL PORT

Ghidra/Framework/Pty/src/main/java/ghidra/pty/unix/UnixPtySessionLeader.
java:51-83: dup the stderr backup descriptor, dup2 the TTY over 0/1/2,
setsid() to become a session leader, ioctl(TIOCSCTTY) to take the
controlling terminal, then execv. Our shell tool stays argv-only
fork+execvp (the threat model holds); this is an OPT-IN PTY mode so
interactive tools (ssh, vim, git rebase -i) work and Ctrl-C becomes a real
signal. POSIX-only: posix_openpt/grantpt/unlockpt/ptsname/setsid/
ioctl(TIOCSCTTY)/dup2/execv.

## LSH memory sketch — PORT TARGET (the compressed KV)

- Ghidra/Framework/Generic/.../lsh/Partition.java:63-85: the signed-random-
  projection hash over a weighted hash vector.
- Ghidra/Features/VersionTracking/.../correlator/program/LSHMultiHash.java:
  32-45 (k×L bands with a DETERMINISTIC seed — `new Random(23)`) and
  :109-131 (banded lookup: candidate retrieval by bucket, not a scan).
- Ghidra/Framework/Generic/.../lsh/vector/LSHCosineVector.java:87-108: the
  compressed form (sorted, weighted, deduped hash entries).

nexus-agent: `agent_memory` is a flat KV — no dedup, no similarity
retrieval, no "is this context already known?" check. The port: a memory
record gains a fixed-size weighted token-hash sketch + a `memory_band(band,
bucket, memory_id)` index table; `remember` merges near-duplicates instead
of appending; and a subagent's memory SEED can be selected by similarity to
the current prompt rather than by recency or hand-written rules. Pair it
with our LLM summarizer (context_compaction.h): LLM summary for the payload,
LSH sketch for the index/selection. Deterministic band seed, hard-coded.

## Tool metadata headers — PORT TARGET (the slash-command catalog)

Ghidra/Features/Base/.../script/ScriptInfo.java:207-232: the metadata
header is parsed LAZILY and re-parsed only when the file mtime changes (a
500-script catalog costs nothing until used); :43-54, :330-371: the tag
vocabulary (@author, @category as a dot-delimited path, @keybinding,
@menupath, @runtime, @importpackage); the description is the free text
BEFORE the first @tag.

nexus-agent: our slash-command overhaul should adopt this schema — a flat
command name, a dotted category for /help grouping, a one-line
description for completion, parsed once at startup from one source of truth
that also drives the dispatcher.

## The typed out-of-process helper protocol (pattern only)

Ghidra/Debug/Debugger-rmi-trace/src/main/proto/trace-rmi.proto: a versioned,
typed protobuf protocol between a host and an out-of-process helper agent,
with launcher scripts under data/debugger-launchers/ (argv-only launch).
The nearest structural analogue to our MCP client — and the template for a
small typed request/response schema instead of ad-hoc JSON lines.

## Auth-module abstraction

Ghidra/Features/GhidraServer/remote/GhidraSSLServerSocket.java +
security/AuthenticationModule.java + JAASAuthenticationModule.java +
AnonymousAuthenticationModule.java: a pluggable authentication seam for a
network-reachable surface (relevant if we ever expose a remote surface).
