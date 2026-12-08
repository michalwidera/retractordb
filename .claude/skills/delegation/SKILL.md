---
name: delegation
description: Reguły delegowania do subagentów z .claude/agents - tabela, co wolno zlecić któremu agentowi i na jakim modelu, rdzeń silnika, kształt promptu, czekanie na powiadomienie, czytanie raportu jako dowodu, ponowienia. Wywołaj przed każdym wywołaniem narzędzia Agent.
---

# Delegowanie do subagentów - tabela i reguły prowadzenia

Delegowanie jest wyjątkiem. Główna sesja zachowuje cel, plan, decyzje projektowe, analizę przyczyny, każdy wniosek przekazywany człowiekowi oraz commit albo handoff, i czyta każdy diff wytworzony przez agenta. Model i effort wybiera człowiek; `high` jest domyślny, `xhigh` dla planowania zmian w kompilatorze albo we współbieżności.

**Why delegation is the exception.** Measured on 2026-10-03 (the #269 session): in the window in which agents worked, the main session cost about four times as much as the agents themselves - every agent report wakes the main session on its whole context, the self-contained prompt is written in the most expensive kind of token, and the main session re-checked what the agents had checked. Delegate only where that overhead is clearly smaller than doing the work in place. A short build, `ninja test`, searches inside this repository, ordinary edits, debug loops that need raw output and the pre-handoff check stay in the main session.

Delegate only this:

| Work | Agent | Model |
|---|---|---|
| A check that runs 10 minutes or longer (`ninja test-valgrind`, `ninja test_gate`, the ablation suite, a full `ctest`), in the background | `test-runner` | Sonnet |
| A large, mechanical change under an approved plan (the same edit across many files, a batch of similar tests), outside the engine core | `implementer` | Sonnet |
| A search across the sibling repositories or deep in the git history that would take the main session more than ~5 searches | `scout` | Sonnet |
| A rule-conformance review of a finished diff, when the human asks for one | `reviewer` | Sonnet |
| Settling one stated hypothesis about a hard defect (rare race, flaky test, divergent results), when the human asks for it; one copy per competing hypothesis, run in parallel | `investigator` | Opus |

**The engine core** is the code that decides what the engine computes or when - `compiler.*`, `SOperations.hpp`, `query.*`, `expressionEvaluator.cpp`, `exprSimplify.*`, `expressionShape.*`, `RQLParser.cpp`, `dataModel.cpp`, `streamInstance.cpp`, `executor_rt.cpp` and anything behind an `RDB_OPT_*` switch - and the code that runs concurrently: `bus.*`, `executorsm*.cpp`, `ipcServer.cpp`, `lockManager.cpp` and signal handlers. Semantic and race fixes concentrate there, and an error in it passes compilation and most tests. Core code is written by the main session on Opus; a large mechanical change in it may go to `implementer` with `model: opus`.

**No Haiku** (decision of 2026-10-04): Haiku wrote a plan despite *Who plans*, and as `test-runner` in #374 started a full `ctest` beside a running `ninja test-valgrind`, so the result had to be thrown away. `rule_guards` rejects `model: haiku` in `.claude/agents/`.

- The delegation prompt is short: goal, paths, exact commands or acceptance criteria, expected report. The agent's definition already carries its rules - do not repeat them.
- Agents load only at session start. If `.claude/agents/` changed during the session, do the work in place - never emulate an agent by pasting its definition into a `general-purpose` prompt.
- While an agent runs in the background, wait for its notification: do not poll it (`ps`, `kill -0`, reading its output file), and do not run the same check in the main session. A check is either delegated or run in place - never both. `one-build-guard.py` refuses a second build or test run beside a running one; `investigator` copies never touch a shared build directory or install.
- An agent's report is evidence, not a verdict. Before telling the human that a check passed, read the verbatim lines it returned (ctest summary, exit codes, `cmp` results); a missing line means the check was not run. Reading those lines is the verification - do not repeat the check.
- Agents never commit, push, open pull requests or touch CI, and the *Publication embargo* in `CLAUDE.md` binds them as it binds the main session. A permission prompt raised by an agent is a stop signal: read the command before approving it.
- Files changed by `implementer` count toward the planning threshold in `CLAUDE.md` (*Planning*), and the main session reads its diff before the handoff.
- A failed agent run is retried at most once, with a corrected prompt; after that the main session does the work itself.
