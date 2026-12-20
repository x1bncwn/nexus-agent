# The model-catalog refresh that never completed (the 20-second boot stall)

**Status:** CONFIRMED by measurement + fixed (2026-12-11). The catalog now
speaks gzip, honours the ETag, and refreshes in the background.

## The symptom

Every boot logged a 20-second gap:

```
10:12:30 nexus-agent starting
10:12:50 ... (the catalog's fetch gave up)
11:11:53 nexus-agent starting
11:12:13 ... (the same)
```

and the catalog NEVER refreshed — not once in the log's history. The
7-day-stale rule therefore fired on every single boot, and the refresh's
failure was discarded (the error never reached the log).

## The measurement (the operator's rule: measure before changing)

| quantity | value |
| --- | --- |
| `https://models.dev/api.json`, uncompressed | **~6.9 MB** |
| the same body with `Accept-Encoding: gzip` | **~720 KB** |
| the host's measured throughput | **~69 KB/s** |
| the fetch's `CURLOPT_TIMEOUT` | **20 s** |
| bytes the 20 s budget buys uncompressed | **~1.4 MB** |

The fetch could not finish inside its own timeout. It was not a flaky
network — it was an arithmetic impossibility, every single time.

Two consequences, both observed:

- the refresh always truncated and failed (`models.dev JSON parse failed`),
  so the cache stayed stale forever;
- the startup call was **synchronous**, so the operator waited the full 20 s
  on every boot for a fetch that could never succeed.

## The fixes

1. **gzip.** `Accept-Encoding: gzip` + `CURLOPT_ACCEPT_ENCODING` →
   ~720 KB instead of ~6.9 MB → the transfer completes in ~10 s. The live
   proof: "model catalog refreshed: 9930 entries across 330 provider(s)" —
   the first successful refresh in the project's history.
2. **ETag.** The cache file carries the server's validator
   (`W/"75f30b18c45185d454d61538f089a87f"`); the refresh sends
   `If-None-Match` and treats **304** as success (no body, no rewrite). Note:
   models.dev itself ignores the header and always answers 200 — the 304 path
   is still correct and is covered by a loopback peer in the test.
3. **The background refresh.** The stale-refresh moved off the boot path into
   a detached thread (`catalogRefreshAsync`), single-flighted behind a mutex
   + condition variable, with the cache written atomically (temp file +
   `rename`). The documented 7-day policy is unchanged — it is no longer
   paid on the boot path.
4. **Honest errors.** The HTTP status and the failure now reach the log
   instead of being discarded.

## opencode parity

opencode's `packages/core/src/models-dev.ts` does the same thing: gzip +
ETag + a background refresh (`Effect.forkScoped(refresh().pipe(...))`)
behind a bundled snapshot floor. The reference had the answer; the port
needed the measurement to show why the fetch was failing here (opencode's
host is faster and its timeout is not 20 s).

## The lesson (portable)

A fetch that "times out" is often a **size** problem, not a network problem.
Measure the body size and the throughput before touching the retry policy:
`Accept-Encoding: gzip` is a one-line change that turns an impossible 20 s
into a 10 s success. And a cache whose refresh is *synchronous* turns every
stale boot into a stall — the refresh belongs in the background, with the
failure visible in the log.
