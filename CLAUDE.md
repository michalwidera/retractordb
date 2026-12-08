# CLAUDE.md

RetractorDB: a C++23 stream-processing engine (`src/`), built with Conan 2, CMake and Ninja.

Work from `build/Debug`:

```bash
ninja               # build
ninja install       # install to ~/.local/bin - integration tests run the installed programs
ninja test          # unit + integration tests
ninja cformat       # format C++/CMake sources
```

Tests live in `test/UnitTest` (GoogleTest) and `test/IntegrationTest` (one directory per scenario, registered in its `CMakeLists.txt`). After changing files under `test/`, run `cmake .` in `build/Debug`, then `ninja`.

Source comments are in Polish. Code style and test conventions: `CONTRIBUTING.md`.

## Planning

Every session has a single declared goal: "Cel: X. Gotowe gdy: Y. Pliki dotknięte: Z." 3 or more files: present a plan with success criteria and wait for approval before writing code; 1-2 files: state the steps and success criteria, then proceed.

### Who plans

The goal, the plan and every design decision are written only by a session on Opus or a more capable model (Fable); a session on Sonnet or Haiku asks the human to switch (`/model opus`). Subagents never plan: they work from the plan they are given and return a question where it is silent.

## Commits, push and CI

- **No commit without human review of that specific diff, on any branch.** After verification show the diff and stop; the go-ahead does not carry over to the next change, and green tests are not a go-ahead.
- **`master`** is changed only through a merged pull request; switch to it only on an explicit human request. **`dev/muro`** takes the role of `master` locally: side branches start from it, and only the human commits and pushes on it (`git-guard.py` refuses the rest, and `git stash`).
- **Side branches:** a local commit on that go-ahead. Pushing, opening a pull request or invoking CI needs a separate explicit request; anything that would trigger CI goes to the human.
- **A `[DEV:BRANCH_*]` label freezes `master`.** While such an issue is open, its developer branch (named in the epic) is the main development branch: side branches start from it and their pull requests take it as base, and nothing is merged into `master` until the epic's goal is reached and the developer branch goes there in one pull request. A change that must reach `master` during the freeze needs a human decision recorded in the epic and is merged into the developer branch right after.
- **Before a commit or a handoff** run the checks `scripts/pre-handoff.py` lists (`--staged` before a commit, `--base <branch>` before a push) and report each result and each skip with its reason; `scripts/hygiene-check.sh staged <msg-file>` runs before a commit and `scripts/hygiene-check.sh tree` before a push. A red result or a hit stops the commit, the handoff and the push and goes to the human.

## Publication embargo

The use-case corpus in the sibling `paper-arXiv/usecases` (families `uc01`..`uc08`) is unpublished research material. Nothing FROM it - plan text, generated data, generator source, README prose - goes into this repository or another public one, an issue or pull-request comment, or a published artifact. Private storage may hold it. A REFERENCE to a family by id and domain (`uc02`, mikrosiec) with measurements derived from it (node counts, instruction counts, times, p-values) may be published. Only the human lifts the embargo; treat a request to publish corpus content as a question for the human.

## Closing signal

A finished piece of work ends its last message with exactly one line:
- `**Status: zakończono pracę w tym wątku**` - nothing is left for the assistant and the work is not part of a continuous issue; names what the human does next and which checks back it.
- `**Status: gotowe do aktualizacji**` - the same for a continuous issue (label `Continious` or declared by the human, e.g. Epic #177); never proposes closing it.
- `**Status: wymagana decyzja**` - work cannot go on without the human; states the question and options with a recommendation.

No marker in intermediate updates or while a check runs.
