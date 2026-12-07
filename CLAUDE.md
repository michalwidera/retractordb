# CLAUDE.md

Binding rules for build, tests, style, collaboration and commit/push/CI. Rules enforced by a check - the `ctest` guards, the hooks in `.claude/hooks/`, `scripts/hygiene-check.sh`, `scripts/pre-handoff.py`, `scripts/ablation-floor.sh` - are not repeated here; the check names the rule when it refuses. Area pitfalls are in `test/CLAUDE.md` and `src/retractor/lib/CLAUDE.md`; `AGENTS.md` adds only the entry point to the external `retractordb-system` skill.

## Build

Conan 2 + CMake + Ninja, set up through `scripts/buildrdb.sh` (options in its usage text). Day-to-day work runs from `build/Debug`: `ninja`, `ninja install` (to `~/.local/bin`, no sudo), `ninja test`, `ninja test-valgrind`, `ninja cformat`. macOS and platform code: the `macos-build` skill; CI in Docker (`ninja test-ci`): the `local-ci` skill.

`ctest` and `ninja test*` return the tail of their output and the path of the full log; read the log instead of re-running the tests.

Integration tests run the installed binaries from the build copy of `test/`; `it_provenance_guard` stops them when either is stale. `cmake .` refreshes the copy and deletes the built unit-test binaries, so `ninja` follows it. Unit tests have no such guard: rebuild before `ctest`.

## Code Style

- C++23, clang-format: `ninja cformat` before a commit.
- Source comments in Polish - intentional. Polish diacritics in comments are allowed (human decision of 2026-10-24); an edited comment follows the spelling of its surroundings and never strips diacritics from a comment that has them.
- Include order - 5 blocks separated by blank lines, sorted case-insensitively within each block. `IncludeBlocks: Preserve` makes blank lines barriers that `cformat` never moves includes across, so keep the blocks by hand:

```cpp
#include "own.hpp"            // 1. own header (.cpp only)

#include <fcntl.h>            // 2. C/POSIX  (<*.h>)

#include <algorithm>          // 3. C++ stdlib  (<name>)

#include <spdlog/spdlog.h>    // 4. third-party

#include "myproject.hpp"      // 5. project headers ("...")
```

- RQL written or edited in a session - tests, examples, documentation - uses only the current syntax: `BINFILE` / `TEXTFILE` / `DEVICE`, and `MIN(s)` / `MAX(s)` / `AVG(s)` / `SUMC(s)` instead of the postfix forms. `rule_guards` keeps a ratchet on `.rql` files; RQL inside Markdown is unchecked. Copying from an older file is no exception; the only exception is a test whose subject is the deprecated form itself.

## Code Guidelines

1. **State assumptions first** - surface ambiguities, push back on overcomplication.
2. **Minimum code** - no speculative features, no single-use abstractions, no impossible-scenario error handling.
3. **Surgical edits** - touch only what the task requires and match the existing style. What looks wrong nearby is reported at the end of the task with file, line and one sentence on why; fixing it is a separate task and needs a separate go-ahead.
4. **Clean your orphans** - remove what YOUR changes made unused; leave pre-existing dead code alone.

## Comparative measurement

**Every performance claim about the engine** - a candidate optimization, a regression, an A/B between two commits - is measured on the eight use-case families `uc01`..`uc08` in the sibling `paper-arXiv/usecases`. The ECG pipeline and the single-node ADD plan are quick probes only; a verdict does not rest on them. Recipe and A/B traps: the `comparative-measurement` skill.

**Publication embargo.** The corpus is unpublished research material. Nothing FROM it - plan text, generated data, generator source, README prose - goes into this repository or another public one, an issue or pull-request comment, or a published artifact. Private storage may hold it. A REFERENCE to a family by id and domain (`uc02`, mikrosiec) with measurements derived from it (node counts, instruction counts, times, p-values) may be published. Only the human lifts the embargo; treat a request to publish corpus content as a question for the human.

## Collaboration Rules

### Session start

Every session has a single declared goal: "Cel: X. Gotowe gdy: Y. Pliki dotknięte: Z." The `SessionStart` hook prints the branch, `git status` and the `master` freeze; before touching code run `ninja cformat` and the relevant `ctest -R ...`. Never start a new topic on top of unrelated uncommitted work; hand over what the initial `cformat` changed as a separate diff.

**Planning threshold:** 3 or more files - present a plan with success criteria and wait for approval before writing code; 1-2 files - state the steps and success criteria, then proceed.

**Who plans.** The goal, the plan and every design decision are written only by a session on Opus or a more capable model (Fable); a session on Sonnet or Haiku asks the human to switch (`/model opus`). Subagents never plan: they work from the plan they are given and return a question where it is silent.

### Delegation to subagents

Delegation is the exception. The main session keeps the goal, the plan, design decisions, root-cause analysis, every conclusion reported to the human and the commit or handoff, and reads every diff an agent produced. Model and effort are the human's choice; `high` is the default, `xhigh` is for planning compiler or concurrency changes. Before any Agent call, invoke the `delegation` skill: what may go to which agent, the engine core, prompts and reports.

### AI watermark hygiene (text)

Text entering the repository - sources, scripts, `.md`, `.rql`, `.g4`, CMake, TOML/YAML, commit messages - is free of AI provenance marks (invisible Unicode, space homoglyphs); images are out of scope. The `watermark-strict.py` hook scans each source file right after an edit; `scripts/hygiene-check.sh staged <msg-file>` runs before a commit and `scripts/hygiene-check.sh tree` before a push, and no commit, push or handoff goes out while either reports a hit. Never paste model, browser or chat output into a source file. A hit in source code: stop and report file, line and codepoint to the human; never sweep a source file with `--in-place`. Recipes: the `watermark-check` skill.

### Commits, push and CI

- **No commit without human review of that specific diff, on any branch.** After verification show the diff and stop; the go-ahead does not carry over to the next change, and green tests are not a go-ahead.
- **`master`** is changed only through a merged pull request; switch to it only on an explicit human request. **`dev/muro`** takes the role of `master` locally: side branches start from it, and only the human commits and pushes on it (`git-guard.py` refuses the rest, and `git stash`).
- **Side branches:** a local commit on that go-ahead. Pushing, opening a pull request or invoking CI needs a separate explicit request; anything that would trigger CI goes to the human.
- **A `[DEV:BRANCH_*]` label freezes `master`.** While such an issue is open, its developer branch (named in the epic) is the main development branch: side branches start from it and their pull requests take it as base, and nothing is merged into `master` until the epic's goal is reached and the developer branch goes there in one pull request. A change that must reach `master` during the freeze needs a human decision recorded in the epic and is merged into the developer branch right after.

### Session end

Every session ends with a local commit on a side branch made on an explicit go-ahead, a handoff of the uncommitted diff, or an explicit note why no commit was created.

**Checks.** `scripts/pre-handoff.py` (`--staged` before a commit, `--base <branch>` before a push) lists the required checks and the skipped ones with their reasons. Run every required check from `build/Debug` and report each result and each skip with its reason, naming the check that does exercise a skipped change. A red result, a Valgrind error or leak, or an unreported check stops the commit, the handoff and the push and goes to the human - never suppressed or worked around. Valgrind runs locally because CI's `commit` workflow lacks it. The Python binding check: the `python-binding-check` skill; skipped Python tests are unperformed coverage and are reported with their reasons. The research gate (`test/research_gate/README.md`) is directional, and a skipped level counts as not run, never as passed.

**Ablation floor.** The `RDB_OPT_*` switches may change how fast the engine computes, never what. When the session touched `compiler.cpp`, the startup-latency or tail rules or code behind an `RDB_OPT_*` switch, run `scripts/ablation-floor.sh` and report the three program paths it prints. Success is the whole suite green: `Val` equal, `Lat` only non-increasing (`paper-arXiv/debs/research_plan.md` §14.20). Only an assertion that a pass FIRED may be disabled under ablation (`rule_guards` checks the form); a red result assertion is a semantics regression or an open finding for the human, never papered over. A test mixing both is split (`test/CLAUDE.md`).

**Closing signal.** When a piece of work is finished, the last message ends with exactly one line:
- `**Status: zakończono pracę w tym wątku**` - nothing is left for the assistant and the work is not part of a continuous issue; names what the human does next and which checks back it.
- `**Status: gotowe do aktualizacji**` - the same for a continuous issue (label `Continious` or declared by the human, e.g. Epic #177); never proposes closing it.
- `**Status: wymagana decyzja**` - work cannot go on without the human; states the question and options with a recommendation.

No marker in an intermediate update or while a check is still running.

### Context hygiene

Warn the user on signs of context degradation - more than ~10 exchanges on one task, drift across unrelated topics, re-asking for information already given; the `tool-count.py` hook adds the ~100-tool-call signal. Say: "Kontekst tej sesji jest długi - rozważ przerwę lub nową sesję od czystego stanu." and suggest (a) committing the current state and ending the session, or (b) deferring the rest to a new session. After an idle break past the prompt-cache lifetime (an hour on a subscription, five minutes on credits), continue in a new session from a handoff note.
