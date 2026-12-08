# Repository instructions for coding agents

1. Read `CLAUDE.md` in full before working in this repository; it is binding, including *Commits, push and CI* and *Publication embargo*. Code style and test conventions are in `CONTRIBUTING.md`.
2. Use the `retractordb-system` skill from the sibling `knowledge-index` repository for every RetractorDB task (`.agents/skills/retractordb-system` is a relative symlink to it; `scripts/install-codex-skill.sh` installs it under `~/.agents/skills/` for the sibling repositories). Run its `scripts/check_freshness.sh` before relying on its notes, and resolve conflicts between sources by its *Source precedence* section.
