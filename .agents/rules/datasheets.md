---
trigger: model_decision
description: Route electronic component specs, pinouts, limits, schematics, and datasheet lookups to the datasheet-worker subagent.
---

# Electronic Component Datasheets Policy

- Never read multi-page PDFs, `cards/*.md`, or call `notebooklm` MCP directly in the main context for component lookups.
- Delegate all electronic component questions (pinouts, ratings, registers, schematics, errata, replacements, Obsidian `[[ID]]` notes) to `datasheet-worker` (`P3M`, `Model="flash_lite"`, `[EFFORT: LOW]`; escalate to `Model="flash"` `[EFFORT: MEDIUM]` for deep TRM/register analysis) via `~/.gemini/config/skills/datasheet-librarian/SKILL.md` (Mode A, the global `datasheet-librarian` skill).
- Require a compact Russian answer (<= 2 KB) with L0/L1/L2 verification badges (`[Карточка]`, `[NotebookLM + раздел]`, `[PDF стр. N — подтверждено]`) and local file paths.
- Treat the read-only Obsidian `Datasheets/` vault folder configured in the global policy as strictly read-only; never create, modify, move, or delete files inside it.
- If a component is missing from the local library and you find an official PDF datasheet online during work, offer to add it to the library (never ingest silently without explicit user confirmation).
- On explicit user request (a user-provided PDF URL, a confirmed discovered URL, or a local downloaded PDF), delegate ingestion to `datasheet-ingestor` (`P5`, `Model="flash"`, `[EFFORT: MEDIUM]`) via `~/.gemini/config/skills/datasheet-librarian/SKILL.md` (`Mode B-URL`, the global `datasheet-librarian` skill).
- Never use `datasheet-worker` for non-datasheet NotebookLM notebooks; route explicit queries to unrelated notebooks through `mcp-worker` (`P2`, `Model="flash_lite"`).
