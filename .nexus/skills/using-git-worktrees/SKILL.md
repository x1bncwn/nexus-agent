---
name: using-git-worktrees
description: Use when starting feature work that needs isolation from current workspace or before executing implementation plans.
---

# Using Git Worktrees

## When to use

Starting feature work that needs isolation from the current
workspace, or before executing implementation plans.

## The rules

1. **The default is the current workspace.** This repo works
   in-place on the `revendor-cpptui` branch by operator preference.
   Worktrees are for when the isolation is genuinely needed.

2. **When needed:**
   ```sh
   git worktree add ../nexus-agent-<feature> -b <feature>
   cd ../nexus-agent-<feature>
   # ... work ...
   git worktree remove ../nexus-agent-<feature>
   ```

3. **The build directory is per-worktree.** Each worktree needs its
   own `build/` — configure fresh with `-G Ninja`.

4. **The test DBs are per-worktree** (`scripts/loadtest/loadtest.db`
   lives inside the worktree). The production `nexus-agent.db` stays
   in the main tree.

5. **Merge back through the main tree.** Do the clean gate in the
   worktree, then merge or cherry-pick from the main tree and
   re-verify.

## What NOT to do

- Do NOT create a worktree for a small fix
- Do NOT share build directories between worktrees
