# The binary tool output that poisoned a session (the NVIDIA 422 of 2026-12-11)

**Status:** CONFIRMED by the recorded payload + a live rig (2026-12-11). The
guard now sits in the ONE model's-view helper (`truncateToolResult`), and all
three model-view paths route through it. **2026-12-12:** the review's edge
holes I1–I4 are fixed — the walk judges the DECODED tree (every string member,
nested included), and the background-job settle notice is gated too (see the
last section). A second review pass found one MAJOR (the cap cut could split a
multi-byte glyph) and one MINOR (the stderr tail's byte slice could start
mid-glyph, turning legitimate text into the marker); both are fixed and
pinned (blocks 20 and 6b).

## The symptom

Every request of a live session died with:

```
{"error": {"message": "input rejected by content safety screening"}}
```

logged as `hard-bail reqId=N ... http=422 curl=No error` — a 422 with no
transport error. Compaction did not help (the body shrank 507 KB → 180 KB and
the request still 422'd), which ruled out "the prompt is simply too big".

## The culprit: ONE tool result, re-sent forever

Session `s-20261211-101230`, event `seq=306` — a `shell` call
(`sh ./build-fix/tests/test_audit_probe`) whose **stderr embedded the ELF
header** of the binary the shell tried to execute:

```
'./build-fix/tests/test_audit_probe: 1: \x7fELF\x02\x01\x01\x03\xb7\x01\xc0\x10@\x98I\x02@8: not found\n...'
```

Measured on the raw DB blob (`CAST(data AS BLOB)` — the column is TEXT but
SQLite does not validate UTF-8):

| property | value |
| --- | --- |
| payload size | 557 bytes (the event), 344 KB in the rig's case |
| valid UTF-8? | **NO** — `0xb7` at position 400 is an invalid start byte |
| control bytes in the decoded `stderr` field | **7** (0x01, 0x02, 0x03, 0x10, DEL 0x7f) |
| NUL byte | none |
| U+FFFD | none (the bytes are raw, not lossily decoded) |

The event sat in the compaction's **retained tail** (the compaction covered
seqs 2..245), so every later request re-shipped it — forever. The 422 was
NVIDIA's content screening seeing binary bytes, not a size problem.

## Why the old code let it through

Three separate gaps, each of which had to close:

1. **The live tool round shipped the RAW result.** The projection bounded the
   model's copy (`truncateToolResult`), but the live round appended the
   plugin's result verbatim (`llama_client.cpp`, the tool-round append). The
   binary bytes entered the context on the very next request.
2. **Nothing detected binary content.** The cap is a SIZE rule; a 137-byte
   ELF header is tiny. The repo already had a content-decided binary rule for
   FILES (`read_file`/`grep`: "a NUL byte in a file's leading chunk means
   not-text") — but not for tool results.
3. **The JSON writer copies invalid UTF-8 verbatim.** RapidJSON's
   `Writer::WriteString` escapes the control characters (`\u0002`) but copies
   bytes ≥ 0x80 raw, so an invalid UTF-8 sequence survives into the wire body
   (and into SQLite, and out of it again). `parseJson` uses
   `kParseStopWhenDoneFlag | kParseIterativeFlag` — no
   `kParseValidateEncodingFlag` — so the parser accepts those bytes too.

The shell plugin was **not** at fault: it spilled the overflow to a file and
named the path in-band, exactly as designed. The tool result's *content* was
binary; the model's copy of it must not be.

## The rule (content-decided — no name/extension lists)

The operator's file rule, extended to tool results:

1. a **NUL byte** anywhere → binary;
2. the **U+FFFD** replacement char → binary (the decode already failed);
3. an **invalid UTF-8 sequence** → binary (the bytes cannot travel as JSON
   text — this is the signal that caught the live payload);
4. **four or more control bytes** → binary (C0 controls except tab, newline,
   CR and ESC — the ANSI color codes are text — plus DEL). Three do not fire:
   the threshold is a density rule, and a text output has none.

The verdict is taken on the **decoded field value**, not on the raw envelope
text: the shell's envelope carries its control bytes ESCAPED (`\u0002`), so
the raw text looks clean while the decoded value holds the bytes.

## Where the guard lives

`src/core/tool_output.h` — `truncateToolResult` is THE model's-view helper,
and it now guarantees two things: **bounded** (16 KiB / 1000 lines, unchanged)
and **text-only** (the new guard). A binary field is replaced by
`[binary output omitted: N bytes]`; the envelope keeps its structure, so the
model still reads the exit code.

Three model-view paths now route through it:

| path | site | before |
| --- | --- | --- |
| the projection (replay) | `session_projection.cpp` | bounded only |
| the live tool round | `llama_client.cpp` (the tool-round append) | **raw and unbounded** |
| the memory distiller | `memory_capture.h` (`captureEventText`) | **raw** |

The LOG keeps every byte — the record stays complete.

## The live proof (the rig)

`/tmp/opencode/perf/binary_guard_rig.sh` drives the real app against a fake
server whose `shell` call runs `cat /bin/true 1>&2` (the ELF header into
stderr). The second request's body carries:

```json
"stderr":"[binary output omitted: 65599 bytes]"
```

and no raw byte. The rig's second half (`binary_resume_rig.sh`) resumes the
same session: the replayed tool message is **byte-identical** to the live
round's ✓ (one gate, no drift). The rig's DB still holds the invalid UTF-8
in the log's `tool/result` event ✓ — the record is complete ✓.

## The 2026-12-12 review: the edge holes (I1–I4) and the decoded-tree walk

A code review of the guard found four edge holes, all confirmed and fixed:

- **I1 — the escape hole (the big one).** The guard inspected only five field
  names (`stdout, stderr, output, content, text`). The shell's envelope can
  carry payload in OTHER members, and the "fallback" judged the **raw JSON
  text** — where the writer has already ESCAPED every control byte
  (`\u0001`). So `{"exit_code":0,"data":"<7 control bytes>"}` passed the guard
  untouched: the raw text looked clean while the value the provider decodes
  held the bytes. A non-object root had the same hole.
- **I2 — the collapse fallbacks.** When the raw-text check fired, the WHOLE
  envelope was replaced by the marker: the model's copy stopped being JSON and
  the exit code was gone — contradicting this file's own banner ("a JSON
  envelope keeps its structure", "the metadata survives").
- **I3 — the background-job settle notice.** The settle notice ships the
  job's stdout/stderr TAILS into the model's context (as a steer or the next
  turn) and was never gated: a `background:true` shell call printing the same
  ELF header reproduced the 422 class with the whole guard bypassed.
- **I4 — missing pins**: an un-inspected field, a non-object root, the
  collapse paths, and the live-vs-replay identity were never asserted.

The fix is ONE recursive walk over the DECODED tree
(`src/core/tool_output.h`):

- `boundStringMembers(node, alloc, limits)` walks objects and arrays
  recursively; every **string** member is judged on its DECODED value and
  bounded IN PLACE: a binary value becomes `[binary output omitted: N bytes]`
  (N = the member's decoded byte count), an over-cap value is cut with the
  truncation marker. The envelope stays valid JSON and its metadata (the exit
  code) survives — I1 and I2 both close.
- The field-name whitelist is GONE from both rules (binary AND cap): the
  content decides, for every member, nested or not — the operator's rule.
- `truncateToolResult` uses the walk for object/array roots; string/scalar
  roots keep the raw-text path; a parse failure keeps the last-resort
  collapse. That collapse is now reachable only by a binary member NAME (the
  keys are literals the tool writers emit — a shape that cannot be trusted is
  replaced wholesale rather than shipped).
- `textOnlyOrBinaryMarker(s)` is the loose-text gate; `JobRegistry::settle`
  runs BOTH tails (`outTail`, `errTail`) through it at the SOURCE, so every
  consumer of the structured settle gets safe text — the notice body, the
  steer into a live turn, the next-turn delivery. The status, the detail and
  the framing stay untouched.

Written down as deliberate trade-offs (the review asked for them):

- **≥4 control bytes** fires the binary verdict. Three control bytes in an
  otherwise textual field ride through (a stray ESC, a form feed): a rare
  miss in exchange for never rewriting a legitimate text field.
- **U+FFFD is binary**: the decode already lost those bytes, so the field is
  not text anymore; the marker is honest where a silently mangled string
  would not be.

The pins (all RED before the fix, green after):

- `tests/test_tool_output.cpp` blocks 15–19: the un-inspected field (escaped
  form — the raw text looks clean), a nested object/array member with its
  sibling surviving, an invalid-UTF-8 payload that must NOT collapse the
  envelope, an ARRAY root, and purity/determinism (the input is untouched,
  the same raw string yields byte-identical output — the live and replay
  copies stay identical). **The idempotence claim is scoped to the BINARY
  path** (the marker has no control bytes). The CAPPED path is deliberately
  not idempotent: the truncation marker is appended AFTER the cut, so a
  second pass sees over-cap text and cuts again. Safe today because every
  call site guards the raw log string ONCE; the note no longer claims
  otherwise (the 2026-12-12 review).
- **The cut lands on a UTF-8 boundary** (block 20, the review's MAJOR): a
  single-line result has no newline near a cut, so the raw byte offset
  decides — and a 3-byte glyph straddling it is SPLIT: the plain path then
  ships INVALID UTF-8 (the 422 class again) and the object path collapses
  the whole envelope in the last-resort net. `cutText` now walks each cut
  back/forward ≤3 bytes to a character boundary (the caller guarantees the
  text already passed the binary verdict, so a glyph is at most 4 bytes).
  The pin places `€` at both offsets (9830 head, 13446 tail) and asserts
  valid UTF-8 on both paths, plus the envelope/exit-code survival.
- `tests/test_memory_capture.cpp` 4d: the distiller's prompt never carries
  the raw bytes, even from an un-inspected field (the distiller is an LLM
  too).
- `tests/test_job_registry.cpp` block 6 + `tests/test_job_notice.cpp`: the
  settle notice carries the marker, never the bytes, while the exit status
  and the stderr text survive (end-to-end, a real child process). **Block
  6b** (the review's MINOR): the stderr tail's last-1024-byte slice can
  start MID-GLYPH — the slice is invalid UTF-8 and the gate would replace a
  legitimate text tail wholesale. Both tails now share the same boundary
  trim (`trimLeadingUtf8Continuation`); the pin asserts the 1022-byte text
  tail survives byte-for-byte.
- `tests/test_session_projection.cpp`: the live call site and the replay
  projection produce BYTE-IDENTICAL output for the same raw log string — a
  resumed session shows the model exactly what the live session did.

Sensitivity was proven by compiling the same assertions against the
reconstructed pre-fix header: 4 failures (the marker missing from the
un-inspected field, the bytes present in the live and distiller copies), then
all-pass against the fixed header.

## The lesson (portable)

A "bound the model's copy" rule is not a "make the text safe" rule. Two
independent gates are needed, and both must sit on the **model's view**, not
on the write: the log is the record (complete, byte-exact) and the model's
copy is the view (bounded, text-only). Every path that feeds an LLM needs the
view — the main request, the compaction prompt, the distiller — and the
cheapest way to keep them honest is ONE helper that all of them call.
