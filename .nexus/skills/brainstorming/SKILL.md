---
name: brainstorming
description: You MUST use this before any creative work — creating features, building components, adding functionality, or modifying behavior. Explores requirements and design before implementation.
---

# Brainstorming

## When to use

BEFORE any creative work — creating features, building components,
adding functionality, or modifying behavior.

## The rules

1. **What is the actual goal?** Not the implementation the operator
   described — the underlying need. Ask "what are you actually trying
   to accomplish?" if the request is ambiguous.

2. **What exists already?** Read the relevant code, config, and
   the project's architecture conventions BEFORE proposing anything.

3. **What are the options?** List 2-3 approaches with their
   trade-offs. The industry-standard one vs. the minimal one vs.
   the pragmatic one. Always mention what the STANDARD approach
   is (what do other tools/agents do?).

4. **What does the operator want?** They rule on direction —
   present the options, let them pick. Do not pick for them.

5. **What is the MINIMAL viable design?** After direction is
   chosen: the smallest thing that solves the problem correctly.
   No gold-plating, no speculative features.

## The most important question

**"Is there an established, industry-standard solution?"** If yes,
use it. Don't invent a custom mechanism when the standard one works
(the native-tools ruling: "no other agent has model-specific code").

## What NOT to do

- Do NOT skip this step and start coding
- Do NOT propose a custom solution when a standard one exists
- Do NOT pick the direction yourself — the operator rules
- Do NOT add features nobody asked for
