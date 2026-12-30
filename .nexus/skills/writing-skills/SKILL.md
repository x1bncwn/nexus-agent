---
name: writing-skills
description: Use when creating new skills, editing existing skills, or verifying skills work before deployment.
---

# Writing Skills

## When to use

Creating new skills, editing existing skills, or verifying skills
work before deployment.

## The rules

1. **Format:** `.nexus/skills/<name>/SKILL.md` (project) or
   `~/.config/nexus-agent/skills/<name>/SKILL.md` (user). Project
   wins collisions.

2. **Front-matter:** `name:` and `description:` — the description
   is what the model sees in the catalog (the system prompt carries
   name + description ONLY; the body loads via the `skill` tool).

3. **The body is OPERATIONAL** — checklists the model can follow,
   not essays. Under ~2KB. Every rule should be actionable.

4. **The description must say WHEN to apply** — "Use when
   encountering any bug..." not "Debugging skill."

5. **Test the skill:** start a fresh session, verify the startup
   log shows it loaded (`skills: loaded N skill(s): <name>`),
   then ask the agent to load it via the `skill` tool and verify
   the body arrives.

6. **Skills are DISCIPLINE, not documentation.** The project's
   reference material lives in its convention docs; the skills carry
   the operational rules
   (check logs first, reproduce before fixing, clean gate, etc.).

## What NOT to do

- Do NOT write a skill that's just documentation
- Do NOT bulk-inject skill bodies into the system prompt
- Do NOT create skills that duplicate the convention docs' content
