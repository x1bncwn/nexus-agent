# Superpowers skill port — COMPLETE

Date: 2026-10-19
Status: LANDED (13 skills ported to .nexus/skills/)

## What was ported

All applicable superpowers skills, adapted to the nexus-agent's
skill format (`.nexus/skills/<name>/SKILL.md` — YAML front-matter +
operational body under ~2KB each):

1. **systematic-debugging** — check logs, reproduce, no guessing, root fix, verify
2. **test-driven-development** — pin test first, watch fail, implement, watch pass, clean gate
3. **verification-before-completion** — evidence before assertions, clean gate + live battery
4. **receiving-code-review** — verify technically, don't blindly implement
5. **requesting-code-review** — verify before requesting, provide evidence
6. **brainstorming** — requirements + design before implementation, standard solutions
7. **dispatching-parallel-agents** — the subagent tool + parallel waves
8. **executing-plans** — read full plan first, verify each step, clean gate
9. **finishing-a-development-branch** — clean gate + live battery + AGENTS.md current
10. **subagent-driven-development** — complete self-contained briefs, verify yourself
11. **using-git-worktrees** — isolation when needed, per-worktree build
12. **writing-plans** — steps with verification, design decisions in the plan
13. **writing-skills** — the skill format + how to test skills

## What was NOT ported (and why)

- `customize-opencode` — opencode-specific, not applicable
- `diagnosing-superpowers` — about diagnosing superpowers sessions specifically
- `using-superpowers` — the meta-skill; the agent's own skill loading mechanism replaces it
- `nexus-tui` — already exists as an agent skill (.opencode/skills/nexus-tui/)

## Verification

The SkillManager discovers from `.nexus/skills/` (project dir — wins
collisions). Each skill has `name:` + `description:` in the front-matter
(what the system prompt catalog carries) and an operational body (what
the `skill` tool loads on demand). Verify with a fresh boot:
the startup log should show the loaded skill count increase.
