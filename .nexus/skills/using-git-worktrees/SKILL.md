---
name: using-git-worktrees
description: Use when starting feature work that needs isolation from current workspace or before executing implementation plans.
---

# Using Git Worktrees

## When to use

Starting feature work that needs isolation from the current
workspace, or before executing implementation plans.

## The rules

1. **The default is the current workspace.** Work in-place unless
   the project's convention says otherwise. Worktrees are for when
   the isolation is genuinely needed.

2. **When needed:**
   ```sh
   git worktree add ../<repo>-<feature> -b <feature>
   cd ../<repo>-<feature>
   # ... work ...
   git worktree remove ../<repo>-<feature>
   ```

3. **The build directory is per-worktree.** Each worktree needs its
   own `build/` — configure fresh with the project's generator.

4. **The test databases are per-worktree** (they live inside the
   worktree). The production database stays in the main tree.

5. **Merge back through the main tree.** Do the clean gate in the
   worktree, then merge or cherry-pick from the main tree and
   re-verify.

## What NOT to do

- Do NOT create a worktree for a small fix
- Do NOT share build directories between worktrees
