# revendor-cpptui → master: the consolidation merge

**Goal:** Land the vendored-TUI branch's work back on `master` (the
AGENTS.md mission: "At some point, this work merges back to `master`"),
with the tree gate-green, ONE canonical build tree, and a push that
happens ONLY on the operator's explicit order.

**Architecture:** Pure git work — no code changes. The branch topology
makes the merge a FAST-FORWARD: `master`'s tip IS the merge base
(0 commits on the master side), so `master` simply advances to
`revendor-cpptui`'s tip.

**Tech Stack:** git. The verification tool is the standing full clean
gate (Ninja, Release, `build/` — see the consolidation note below).

**Spec:** the operator's directive (2026-12-20): "we need to start
committing uncommitted work, we need to consolidate one build tree now,
and then we need to plan cpptui-revendor -> master merge, and when all is
good, i will order a push."

## Global Constraints

- **NO PUSH without the operator's explicit order.** Every step below
  stops short of `git push`. The push itself is a separate operator
  command.
- The merge must start from a CLEAN tree and a gate-green tip.
- `main` is an INDEPENDENT history line (its root is a different
  "Initial commit", synced with `origin/main`). It is NOT touched by this
  merge; its fate is an explicit operator decision at push time.

## Where the branches are (verified 2026-12-20)

| branch             | tip      | vs origin                    |
|--------------------|----------|------------------------------|
| `revendor-cpptui`  | e1fcd79  | 14 ahead, 0 behind           |
| `master` (local)   | 680e0c3  | 13 ahead, 0 behind           |
| `origin/master`    | 680e0c3^13 | —                          |
| `main`             | bc78053  | 0 / 0 (independent root; NOT the merge source or target) |

- `git merge-base master revendor-cpptui` = `680e0c3` = master's tip →
  the merge is a fast-forward by construction.
- The 13 master-only commits (the TUI/gauge/harness work) and the 14th
  (e1fcd79, the RapidJSON migration + December hardening + the
  provider-pool lease) all ride into master together.
- Note: the operator says "cpptui-revendor"; the branch's real name is
  `revendor-cpptui`.

## The build-tree consolidation (DONE alongside this plan, 2026-12-20)

Five build trees had accumulated (`build`, `build-cat`, `build-fix`,
`build-o3`, `build-prof`). ONE canonical tree remains: **`build/`**
(the tree AGENTS.md's build commands already name), configured fresh
with `-G Ninja -DCMAKE_BUILD_TYPE=Release` — the SAME flag set the
verified `build-cat` used, so the 19 tracked `tools/lib/libtool_*.so`
binaries stay byte-identical. The full clean gate ran in it before the
old trees were deleted. `build-cat`/`build-fix`/`build-o3`/`build-prof`
are removed; every command below uses `build/`.

## Step 1 — pre-merge invariants (checklist)

1. `git status --porcelain` is EMPTY (the work is committed — e1fcd79).
2. The full clean gate is green ON THE TIP:
   `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
   → 80/80 passed. Run this immediately before the merge; a stale green
   does not count.
3. The tracked plugin binaries are in step:
   `for f in tools/lib/libtool_*.so; do cmp "$f" "build/tools/lib/$(basename $f)"; done`
   → 19/19 identical.
4. No API keys anywhere committable: `config.json`/`config.local.json`
   are gitignored (verified) and the staged-diff secret scan hits 0.

## Step 2 — the merge

```sh
git checkout master
git merge --ff-only revendor-cpptui
```

- `--ff-only` FAILS LOUDLY if master moved since the topology was
  verified (a new commit landed on master) — that is the desired
  behavior: re-verify the topology, do not guess.
- If a true merge commit is ever REQUIRED instead (master moved with
  divergent work), STOP and take the new topology to the operator — do
  not resolve conflicts unilaterally.
- After the ff: `master` = e1fcd79, `revendor-cpptui` still points at the
  same commit (the branch label can be deleted at push time — operator's
  call).

## Step 3 — the push (ONLY on the operator's explicit order)

- Minimum: `git push origin master` — origin/master advances 13 → 14
  commits.
- Decision point A — the topic branch: also push `revendor-cpptui`
  (`git push origin revendor-cpptui`) to keep the remote label in sync,
  or delete it locally and remotely once master carries the work. Default
  recommendation: push it once, delete later.
- Decision point B — `main`: LEAVE ALONE by default. It has an
  independent root; resetting it to master rewrites published history
  and needs an explicit operator instruction. If the operator wants main
  to track the merged master, the safe form is a merge commit on main
  (`git checkout main && git merge master`), never a force-push.

## Step 4 — post-merge verification

1. `git log --oneline -1 master` shows e1fcd79.
2. `git status --porcelain` empty; the working tree is unchanged by the
   checkout (same content), so `cmake --build build` must print
   `ninja: no work to do.`
3. One `ctest --test-dir build` pass as the master-tip sanity (cheap —
   everything is already built).

## Rollback

- Before the push: `git checkout revendor-cpptui && git branch -f master
  680e0c3` restores master's tip exactly (nothing was pushed, nothing is
  lost).
- After a push: the push is the point of no return by definition — which
  is why it waits for the explicit operator order and a green gate.
